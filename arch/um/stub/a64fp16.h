/*
 * Darwin arch/um: ARMv8.2's half-precision arithmetic (FEAT_FP16) and FMLAL (FEAT_FHM), done in the process when one
 * traps on an ARMv8.0 core (the stub's SIGILL, stub.c, after a64v80.h's atomics).
 *
 * iOS 27's dyld cache has some 78 thousand half-precision instructions -- libBNNS, VideoToolbox, CoreGraphics,
 * vImage, RenderBox, QuartzCore, whose comparison of a half against 1.0 is the first backboardd meets -- without
 * asking the processor first. A Cortex-A53, A72 or A73 has none of them. Each is done here on the single- and
 * double-precision arithmetic ARMv8.0 has, as the ARM ARM's pseudocode does it:
 *
 *   - the halves are widened bit for bit (a signalling NaN stays one; a denormal is normalized, or with FPCR.FZ16 made
 *     a zero, without IDC), so that the processor's own single-precision instruction picks the NaN, raises the
 *     invalid operation and gives the default NaN as the half-precision one would;
 *   - the result is narrowed to a half under the thread's rounding mode. A sum, difference, product, quotient or
 *     square root rounded to single and then to half is the one rounded to half once (24 >= 2 * 11 + 2 bits, and
 *     two directed roundings the same way are one); a fused one -- FMLA, FMADD, FRECPS, FRSQRTS -- is computed in
 *     double toward zero with its last bit set when inexact (round to odd: 53 >= 11 + 2), and then narrowed: the same;
 *   - the flags are the operation's and the narrowing's, which finds a tiny inexact result itself (UFC); with FZ16 a
 *     tiny result is a zero with UFC alone;
 *   - FRECPE, FRSQRTE and FRECPX are the pseudocode's, on integers; FMLAL is the processor's single-precision fused
 *     multiply-add of the halves widened, its addend and result single as the thread's FPCR has them (FZ too).
 *
 * The processor's FPCR and FPSR are the handler's to use: the thread's come back from its signal frame.
 *
 * a64fp16_emulate(insn, regs): 1 done (the caller moves the PC past it), 0 not one of these.
 */
#ifndef A64FP16_H
#define A64FP16_H

#include <stdint.h>

/* the trapped thread's registers: x0 .. x30, PSTATE (NZCV), the SIMD and FP registers and their control */
struct a64fp_regs {
	uint64_t        *x;
	uint64_t        *pstate;
	__uint128_t     *v;
	uint32_t        *fpsr, *fpcr;
};

#define A64FP_IOC       0x01u
#define A64FP_DZC       0x02u
#define A64FP_OFC       0x04u
#define A64FP_UFC       0x08u
#define A64FP_IXC       0x10u
#define A64FP_FZ16      (1u << 19)
#define A64FP_RMODE     (3u << 22)
#define A64FP_RZ        (3u << 22)
#define A64FP_FZ        (1u << 24)
#define A64FP_DN        (1u << 25)

/* ---- the processor's arithmetic, in single and double ------------------------------------------------------------ */

#define A64FP_ASM       ".arch_extension fp\n\t.arch_extension simd\n\t"

/* the processor's FPCR for what follows (its flags cleared) */
static inline void
a64fp_mode(uint32_t fpcr)
{
	__asm__ volatile (A64FP_ASM "msr fpcr, %0\n\tmsr fpsr, xzr" : : "r"((uint64_t)fpcr) : "memory");
}

static inline uint32_t
a64fp_flags(void)
{
	uint64_t f;

	__asm__ volatile (A64FP_ASM "mrs %0, fpsr" : "=r"(f) : : "memory");
	return (uint32_t)f;
}

#define A64FP_S2(name, op)                                                                                             \
	static inline uint32_t name(uint32_t a, uint32_t b)                                                            \
	{                                                                                                              \
		uint64_t r;                                                                                            \
		__asm__ volatile (A64FP_ASM "fmov s0, %w1\n\tfmov s1, %w2\n\t" op " s0, s0, s1\n\tfmov %w0, s0"       \
		    : "=r"(r) : "r"(a), "r"(b) : "v0", "v1", "memory");                                                \
		return (uint32_t)r;                                                                                    \
	}
A64FP_S2(a64fp_sadd, "fadd")
A64FP_S2(a64fp_ssub, "fsub")
A64FP_S2(a64fp_smul, "fmul")
A64FP_S2(a64fp_sdiv, "fdiv")
A64FP_S2(a64fp_smax, "fmax")
A64FP_S2(a64fp_smin, "fmin")
A64FP_S2(a64fp_smaxnm, "fmaxnm")
A64FP_S2(a64fp_sminnm, "fminnm")
A64FP_S2(a64fp_smulx, "fmulx")
A64FP_S2(a64fp_scmeq, "fcmeq")
A64FP_S2(a64fp_scmge, "fcmge")
A64FP_S2(a64fp_scmgt, "fcmgt")
A64FP_S2(a64fp_sacge, "facge")
A64FP_S2(a64fp_sacgt, "facgt")

#define A64FP_S1(name, op)                                                                                             \
	static inline uint32_t name(uint32_t a)                                                                        \
	{                                                                                                              \
		uint64_t r;                                                                                            \
		__asm__ volatile (A64FP_ASM "fmov s0, %w1\n\t" op " s0, s0\n\tfmov %w0, s0"                          \
		    : "=r"(r) : "r"(a) : "v0", "memory");                                                              \
		return (uint32_t)r;                                                                                    \
	}
A64FP_S1(a64fp_ssqrt, "fsqrt")
A64FP_S1(a64fp_sfrintn, "frintn")
A64FP_S1(a64fp_sfrintp, "frintp")
A64FP_S1(a64fp_sfrintm, "frintm")
A64FP_S1(a64fp_sfrintz, "frintz")
A64FP_S1(a64fp_sfrinta, "frinta")
A64FP_S1(a64fp_sfrintx, "frintx")
A64FP_S1(a64fp_sfrinti, "frinti")

/* to a 64-bit integer, rounded as the instruction says (N, P, M, Z, A), signed or not */
#define A64FP_SX(name, op)                                                                                             \
	static inline uint64_t name(uint32_t a)                                                                        \
	{                                                                                                              \
		uint64_t r;                                                                                            \
		__asm__ volatile (A64FP_ASM "fmov s0, %w1\n\t" op " %0, s0" : "=r"(r) : "r"(a) : "v0", "memory");   \
		return r;                                                                                              \
	}
A64FP_SX(a64fp_cvtns, "fcvtns")
A64FP_SX(a64fp_cvtps, "fcvtps")
A64FP_SX(a64fp_cvtms, "fcvtms")
A64FP_SX(a64fp_cvtzs, "fcvtzs")
A64FP_SX(a64fp_cvtas, "fcvtas")
A64FP_SX(a64fp_cvtnu, "fcvtnu")
A64FP_SX(a64fp_cvtpu, "fcvtpu")
A64FP_SX(a64fp_cvtmu, "fcvtmu")
A64FP_SX(a64fp_cvtzu, "fcvtzu")
A64FP_SX(a64fp_cvtau, "fcvtau")

static inline uint32_t
a64fp_s2h(uint32_t a)
{
	uint64_t r;

	__asm__ volatile (A64FP_ASM "fmov s0, %w1\n\tfcvt h0, s0\n\tfmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "memory");
	return (uint32_t)r & 0xffff;
}

static inline uint32_t
a64fp_d2h(uint64_t a)
{
	uint64_t r;

	__asm__ volatile (A64FP_ASM "fmov d0, %1\n\tfcvt h0, d0\n\tfmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "memory");
	return (uint32_t)r & 0xffff;
}

/* a 32-bit integer to single (exact for the 16-bit ones it is given) */
static inline uint32_t
a64fp_i2s(uint32_t a, int uns)
{
	uint64_t r;

	if (uns) {
		__asm__ volatile (A64FP_ASM "ucvtf s0, %w1\n\tfmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "memory");
	} else {
		__asm__ volatile (A64FP_ASM "scvtf s0, %w1\n\tfmov %w0, s0" : "=r"(r) : "r"(a) : "v0", "memory");
	}
	return (uint32_t)r;
}

static inline uint64_t
a64fp_x2d(uint64_t a, int uns)
{
	uint64_t r;

	if (uns) {
		__asm__ volatile (A64FP_ASM "ucvtf d0, %1\n\tfmov %0, d0" : "=r"(r) : "r"(a) : "v0", "memory");
	} else {
		__asm__ volatile (A64FP_ASM "scvtf d0, %1\n\tfmov %0, d0" : "=r"(r) : "r"(a) : "v0", "memory");
	}
	return r;
}

static inline uint64_t
a64fp_dmul(uint64_t a, uint64_t b)
{
	uint64_t r;

	__asm__ volatile (A64FP_ASM "fmov d0, %1\n\tfmov d1, %2\n\tfmul d0, d0, d1\n\tfmov %0, d0"
	    : "=r"(r) : "r"(a), "r"(b) : "v0", "v1", "memory");
	return r;
}

/* a + n * m, rounded once */
static inline uint64_t
a64fp_dfma(uint64_t a, uint64_t n, uint64_t m)
{
	uint64_t r;

	__asm__ volatile (A64FP_ASM "fmov d0, %1\n\tfmov d1, %2\n\tfmov d2, %3\n\tfmadd d0, d1, d2, d0\n\tfmov %0, d0"
	    : "=r"(r) : "r"(a), "r"(n), "r"(m) : "v0", "v1", "v2", "memory");
	return r;
}

static inline uint32_t
a64fp_sfma(uint32_t a, uint32_t n, uint32_t m)
{
	uint64_t r;

	__asm__ volatile (A64FP_ASM "fmov s0, %w1\n\tfmov s1, %w2\n\tfmov s2, %w3\n\tfmadd s0, s1, s2, s0\n\tfmov %w0, s0"
	    : "=r"(r) : "r"(a), "r"(n), "r"(m) : "v0", "v1", "v2", "memory");
	return (uint32_t)r;
}

/* FRECPS, FRSQRTS: 2 - n * m and (3 - n * m) / 2, each rounded once */
static inline uint64_t
a64fp_dstep(uint64_t n, uint64_t m, int rsqrt)
{
	uint64_t r;

	if (rsqrt) {
		__asm__ volatile (A64FP_ASM "fmov d0, %1\n\tfmov d1, %2\n\tfrsqrts d0, d0, d1\n\tfmov %0, d0"
		    : "=r"(r) : "r"(n), "r"(m) : "v0", "v1", "memory");
	} else {
		__asm__ volatile (A64FP_ASM "fmov d0, %1\n\tfmov d1, %2\n\tfrecps d0, d0, d1\n\tfmov %0, d0"
		    : "=r"(r) : "r"(n), "r"(m) : "v0", "v1", "memory");
	}
	return r;
}

/* NZCV of a comparison (FCMPE: a quiet NaN raises the invalid operation too) */
static inline uint32_t
a64fp_scmp(uint32_t a, uint32_t b, int signalling)
{
	uint64_t r;

	if (signalling) {
		__asm__ volatile (A64FP_ASM "fmov s0, %w1\n\tfmov s1, %w2\n\tfcmpe s0, s1\n\tmrs %0, nzcv"
		    : "=r"(r) : "r"(a), "r"(b) : "v0", "v1", "cc", "memory");
	} else {
		__asm__ volatile (A64FP_ASM "fmov s0, %w1\n\tfmov s1, %w2\n\tfcmp s0, s1\n\tmrs %0, nzcv"
		    : "=r"(r) : "r"(a), "r"(b) : "v0", "v1", "cc", "memory");
	}
	return (uint32_t)r;
}

/* ---- halves ------------------------------------------------------------------------------------------------------ */

struct a64fp_ctx {
	uint32_t        fpcr;   /* the thread's */
	uint32_t        flags;  /* the FPSR's cumulative flags raised */
};

/* the processor's FPCR for an operation of the thread's: its rounding mode and default NaN */
#define A64FP_HW(c)     ((c)->fpcr & (A64FP_RMODE | A64FP_DN))

/* a half as the single of the same value, bit for bit */
static inline uint32_t
a64fp_h2s(const struct a64fp_ctx *c, uint32_t h)
{
	const uint32_t sign = (h & 0x8000u) << 16;
	uint32_t e = (h >> 10) & 31, f = h & 0x3ff;

	if (e == 31) {
		return sign | 0x7f800000u | f << 13;
	}
	if (e == 0) {
		if (f == 0 || (c->fpcr & A64FP_FZ16)) {
			return sign;
		}
		for (e = 1; !(f & 0x400); e--) {
			f <<= 1;
		}
		f &= 0x3ff;
	}
	return sign | (e + 112) << 23 | f << 13;
}

/* a single of a half's (never a denormal) as the double of the same value, bit for bit */
static inline uint64_t
a64fp_s2d(uint32_t s)
{
	const uint64_t sign = (uint64_t)(s >> 31) << 63, f = s & 0x7fffff;
	const uint32_t e = (s >> 23) & 255;

	if (e == 255) {
		return sign | 0x7ff0000000000000ull | f << 29;
	}
	if (e == 0) {
		return sign;
	}
	return sign | (uint64_t)(e + 896) << 52 | f << 29;
}

/*
 * The half of a result the processor gave in single (x) as the thread's FPCR rounds it, the flags raised meanwhile
 * with the narrowing's. The narrowing finds an underflow itself (a single of halves' that is tiny, below 2^-14, and
 * not the exact result is not a half either); with FZ16 a tiny result is a zero, with UFC alone.
 */
static inline uint32_t
a64fp_narrow_s(struct a64fp_ctx *c, uint32_t x)
{
	const uint32_t ax = x & 0x7fffffff, before = a64fp_flags();
	const int tiny = ax != 0 && ax < 0x38800000u;

	if (tiny && (c->fpcr & A64FP_FZ16)) {
		c->flags |= (before & ~(A64FP_IXC | A64FP_UFC)) | A64FP_UFC;
		return (x >> 16) & 0x8000;
	}
	const uint32_t h = a64fp_s2h(x);
	c->flags |= before | a64fp_flags();
	return h;
}

/* the same for a double rounded to odd (a64fp_odd()), with the flags raised before (the processor's are cleared here) */
static inline uint32_t
a64fp_narrow_d(struct a64fp_ctx *c, uint64_t x, uint32_t before)
{
	const uint64_t ax = x & 0x7fffffffffffffffull;
	const int tiny = ax != 0 && ax < 0x3f10000000000000ull;

	if (tiny && (c->fpcr & A64FP_FZ16)) {
		c->flags |= (before & ~(A64FP_IXC | A64FP_UFC)) | A64FP_UFC;
		return (uint32_t)(x >> 48) & 0x8000;
	}
	a64fp_mode(A64FP_HW(c));
	const uint32_t h = a64fp_d2h(x);
	c->flags |= before | a64fp_flags();
	return h;
}

/*
 * A result the processor computed in double toward zero (x, with the flags f), made the exact one's round-to-odd: its
 * last bit set where inexact. An exact zero is computed again in the thread's rounding mode, which gives its sign.
 */
static inline uint64_t
a64fp_odd(uint64_t x, uint32_t f)
{
	return (f & A64FP_IXC) ? x | 1 : x;
}

static inline int
a64fp_dzero(uint64_t x)
{
	return (x & 0x7fffffffffffffffull) == 0;
}

static inline int
a64fp_dnan(uint64_t x)
{
	return (x & 0x7fffffffffffffffull) > 0x7ff0000000000000ull;
}

/* FPProcessNaN of one operand */
static inline uint32_t
a64fp_nan1(struct a64fp_ctx *c, uint32_t h)
{
	if (!(h & 0x200)) {
		c->flags |= A64FP_IOC;
		h |= 0x200;
	}
	return (c->fpcr & A64FP_DN) ? 0x7e00 : h;
}

enum {
	A64FP_ADD, A64FP_SUB, A64FP_MUL, A64FP_DIV, A64FP_MAX, A64FP_MIN, A64FP_MAXNM, A64FP_MINNM, A64FP_MULX,
	A64FP_ABD, A64FP_NMUL, A64FP_CMEQ, A64FP_CMGE, A64FP_CMGT, A64FP_ACGE, A64FP_ACGT, A64FP_RECPS, A64FP_RSQRTS,
};

/* an operation of two halves; a comparison's result is all ones or zero */
static uint32_t
a64fp_h2(struct a64fp_ctx *c, int op, uint32_t a, uint32_t b)
{
	const uint32_t sa = a64fp_h2s(c, a), sb = a64fp_h2s(c, b);
	uint32_t x = 0;

	if (op == A64FP_RECPS || op == A64FP_RSQRTS) {
		const uint64_t da = a64fp_s2d(sa), db = a64fp_s2d(sb);
		a64fp_mode((A64FP_HW(c) & ~A64FP_RMODE) | A64FP_RZ);
		uint64_t r = a64fp_dstep(da, db, op == A64FP_RSQRTS);
		uint32_t f = a64fp_flags();
		if (a64fp_dzero(r) && !(f & A64FP_IXC)) {
			a64fp_mode(A64FP_HW(c));
			r = a64fp_dstep(da, db, op == A64FP_RSQRTS);
			f = a64fp_flags();
		} else if (!a64fp_dnan(r)) {
			r = a64fp_odd(r, f);
		}
		return a64fp_narrow_d(c, r, f);
	}
	a64fp_mode(A64FP_HW(c));
	switch (op) {
	case A64FP_ADD: x = a64fp_sadd(sa, sb); break;
	case A64FP_SUB: x = a64fp_ssub(sa, sb); break;
	case A64FP_MUL: x = a64fp_smul(sa, sb); break;
	case A64FP_DIV: x = a64fp_sdiv(sa, sb); break;
	case A64FP_MAX: x = a64fp_smax(sa, sb); break;
	case A64FP_MIN: x = a64fp_smin(sa, sb); break;
	case A64FP_MAXNM: x = a64fp_smaxnm(sa, sb); break;
	case A64FP_MINNM: x = a64fp_sminnm(sa, sb); break;
	case A64FP_MULX: x = a64fp_smulx(sa, sb); break;
	/* (FABD and FNMUL: the sign changed after the rounding, a NaN's too) */
	case A64FP_ABD: return a64fp_narrow_s(c, a64fp_ssub(sa, sb)) & 0x7fff;
	case A64FP_NMUL: return a64fp_narrow_s(c, a64fp_smul(sa, sb)) ^ 0x8000;
	default:
		switch (op) {
		case A64FP_CMEQ: x = a64fp_scmeq(sa, sb); break;
		case A64FP_CMGE: x = a64fp_scmge(sa, sb); break;
		case A64FP_CMGT: x = a64fp_scmgt(sa, sb); break;
		case A64FP_ACGE: x = a64fp_sacge(sa, sb); break;
		default: x = a64fp_sacgt(sa, sb); break;
		}
		c->flags |= a64fp_flags();
		return x ? 0xffff : 0;
	}
	return a64fp_narrow_s(c, x);
}

/* a + n * m rounded once to half (FMLA, FMADD; the caller negates for FMLS, FMSUB, FNMADD, FNMSUB) */
static uint32_t
a64fp_hfma(struct a64fp_ctx *c, uint32_t a, uint32_t n, uint32_t m)
{
	const uint64_t da = a64fp_s2d(a64fp_h2s(c, a)), dn = a64fp_s2d(a64fp_h2s(c, n)), dm = a64fp_s2d(a64fp_h2s(c, m));

	a64fp_mode((A64FP_HW(c) & ~A64FP_RMODE) | A64FP_RZ);
	uint64_t r = a64fp_dfma(da, dn, dm);
	uint32_t f = a64fp_flags();
	if (a64fp_dzero(r) && !(f & A64FP_IXC)) {
		a64fp_mode(A64FP_HW(c));
		r = a64fp_dfma(da, dn, dm);
		f = a64fp_flags();
	} else if (!a64fp_dnan(r)) {
		r = a64fp_odd(r, f);
	}
	return a64fp_narrow_d(c, r, f);
}

/* an integer (64 bits at most, signed or not) to half, scaled by 2^-fbits: in double rounded to odd, then narrowed */
static uint32_t
a64fp_i2h(struct a64fp_ctx *c, uint64_t i, int uns, unsigned fbits)
{
	a64fp_mode((A64FP_HW(c) & ~A64FP_RMODE) | A64FP_RZ);
	uint64_t r = a64fp_x2d(i, uns);
	const uint32_t f = a64fp_flags();
	if (fbits != 0 && !a64fp_dzero(r)) {
		r = a64fp_dmul(r, (uint64_t)(1023 - fbits) << 52);
	}
	return a64fp_narrow_d(c, a64fp_odd(r, f), f);
}

/* a half to an integer of bits bits, scaled by 2^fbits and rounded as rnd says (0 N, 1 P, 2 M, 3 Z, 4 A) */
static uint64_t
a64fp_h2i(struct a64fp_ctx *c, uint32_t h, int rnd, int uns, unsigned bits, unsigned fbits)
{
	uint32_t s = a64fp_h2s(c, h);
	uint64_t r;

	a64fp_mode(A64FP_HW(c));
	if (fbits != 0) {
		s = a64fp_smul(s, (127 + fbits) << 23);        /* (exact: a power of two) */
	}
	switch (rnd + (uns ? 5 : 0)) {
	case 0: r = a64fp_cvtns(s); break;
	case 1: r = a64fp_cvtps(s); break;
	case 2: r = a64fp_cvtms(s); break;
	case 3: r = a64fp_cvtzs(s); break;
	case 4: r = a64fp_cvtas(s); break;
	case 5: r = a64fp_cvtnu(s); break;
	case 6: r = a64fp_cvtpu(s); break;
	case 7: r = a64fp_cvtmu(s); break;
	case 8: r = a64fp_cvtzu(s); break;
	default: r = a64fp_cvtau(s); break;
	}
	c->flags |= a64fp_flags();
	if (bits < 64) {
		const uint64_t top = uns ? (1ull << bits) - 1 : (1ull << (bits - 1)) - 1;
		if (uns && r > top) {
			r = top;
			c->flags |= A64FP_IOC;
		} else if (!uns && (int64_t)r > (int64_t)top) {
			r = top;
			c->flags |= A64FP_IOC;
		} else if (!uns && (int64_t)r < -(int64_t)top - 1) {
			r = (uint64_t)(-(int64_t)top - 1);
			c->flags |= A64FP_IOC;
		}
		r &= (1ull << bits) - 1;
	}
	return r;
}

/* FRINTN .. FRINTI (rnd: 0 N, 1 P, 2 M, 3 Z, 4 A, 5 X, 6 I): exact in half */
static uint32_t
a64fp_hrint(struct a64fp_ctx *c, uint32_t h, int rnd)
{
	const uint32_t s = a64fp_h2s(c, h);
	uint32_t x;

	a64fp_mode(A64FP_HW(c));
	switch (rnd) {
	case 0: x = a64fp_sfrintn(s); break;
	case 1: x = a64fp_sfrintp(s); break;
	case 2: x = a64fp_sfrintm(s); break;
	case 3: x = a64fp_sfrintz(s); break;
	case 4: x = a64fp_sfrinta(s); break;
	case 5: x = a64fp_sfrintx(s); break;
	default: x = a64fp_sfrinti(s); break;
	}
	return a64fp_narrow_s(c, x);
}

static uint32_t
a64fp_hsqrt(struct a64fp_ctx *c, uint32_t h)
{
	const uint32_t s = a64fp_h2s(c, h);

	a64fp_mode(A64FP_HW(c));
	return a64fp_narrow_s(c, a64fp_ssqrt(s));
}

/* RecipEstimate() and RecipSqrtEstimate(): 9 bits in, 9 out */
static inline unsigned
a64fp_recip_estimate(unsigned a)
{
	a = a * 2 + 1;
	return ((1u << 19) / a + 1) / 2;
}

static inline unsigned
a64fp_rsqrt_estimate(unsigned a)
{
	uint64_t b = 512;

	if (a < 256) {
		a = a * 2 + 1;
	} else {
		a = (a >> 1) << 1;
		a = (a + 1) * 2;
	}
	while ((uint64_t)a * (b + 1) * (b + 1) < (1ull << 28)) {
		b++;
	}
	return (unsigned)((b + 1) / 2);
}

static inline int
a64fp_hzero(const struct a64fp_ctx *c, uint32_t h)
{
	return (h & 0x7c00) == 0 && ((h & 0x3ff) == 0 || (c->fpcr & A64FP_FZ16));
}

/* FPRecipEstimate() of a half */
static uint32_t
a64fp_hrecpe(struct a64fp_ctx *c, uint32_t h)
{
	const uint32_t sign = h & 0x8000, e = (h >> 10) & 31, f = h & 0x3ff;
	const uint64_t mask52 = (1ull << 52) - 1;

	if (e == 31) {
		return f ? a64fp_nan1(c, h) : sign;
	}
	if (a64fp_hzero(c, h)) {
		c->flags |= A64FP_DZC;
		return sign | 0x7c00;
	}
	if (e == 0 && f < 0x100) {      /* below 2^-16: the result overflows */
		const uint32_t rm = (c->fpcr >> 22) & 3;
		const int inf = rm == 0 || (rm == 1 && !sign) || (rm == 2 && sign);
		c->flags |= A64FP_OFC | A64FP_IXC;
		return sign | (inf ? 0x7c00 : 0x7bff);
	}
	if ((c->fpcr & A64FP_FZ16) && e >= 29) {
		c->flags |= A64FP_UFC;
		return sign;
	}
	uint64_t frac = (uint64_t)f << 42;
	int exp = (int)e;
	if (exp == 0) {
		if (!((frac >> 51) & 1)) {
			exp = -1;
			frac = (frac << 2) & mask52;
		} else {
			frac = (frac << 1) & mask52;
		}
	}
	int rexp = 29 - exp;
	frac = (uint64_t)(a64fp_recip_estimate(0x100 | (unsigned)(frac >> 44)) & 0xff) << 44;
	if (rexp == 0) {
		frac = (1ull << 51) | (frac >> 1);
	} else if (rexp == -1) {
		frac = (1ull << 50) | (frac >> 2);
		rexp = 0;
	}
	return sign | ((uint32_t)rexp & 31) << 10 | (uint32_t)(frac >> 42);
}

/* FPRSqrtEstimate() of a half */
static uint32_t
a64fp_hrsqrte(struct a64fp_ctx *c, uint32_t h)
{
	const uint32_t sign = h & 0x8000, e = (h >> 10) & 31, f = h & 0x3ff;
	const uint64_t mask52 = (1ull << 52) - 1;

	if (e == 31 && f) {
		return a64fp_nan1(c, h);
	}
	if (a64fp_hzero(c, h)) {
		c->flags |= A64FP_DZC;
		return sign | 0x7c00;
	}
	if (sign) {
		c->flags |= A64FP_IOC;
		return 0x7e00;
	}
	if (e == 31) {
		return 0;
	}
	uint64_t frac = (uint64_t)f << 42;
	int exp = (int)e;
	if (exp == 0) {
		while (!((frac >> 51) & 1)) {
			frac = (frac << 1) & mask52;
			exp--;
		}
		frac = (frac << 1) & mask52;
	}
	const unsigned scaled = (exp & 1) == 0 ? 0x100 | (unsigned)(frac >> 44) : 0x80 | (unsigned)(frac >> 45);
	const int rexp = (44 - exp) / 2;
	return ((uint32_t)rexp & 31) << 10 | (a64fp_rsqrt_estimate(scaled) & 0xff) << 2;
}

/* FPRecpX() of a half */
static uint32_t
a64fp_hrecpx(struct a64fp_ctx *c, uint32_t h)
{
	const uint32_t sign = h & 0x8000, e = (h >> 10) & 31;

	if (e == 31 && (h & 0x3ff)) {
		return a64fp_nan1(c, h);
	}
	return sign | (e == 0 ? 30u : (~e & 31)) << 10;
}

/* VFPExpandImm() for a half */
static inline uint32_t
a64fp_imm8(uint32_t imm8)
{
	const uint32_t b6 = (imm8 >> 6) & 1;

	return ((imm8 >> 7) & 1) << 15 | ((b6 ^ 1) << 4 | (b6 ? 0xc : 0) | ((imm8 >> 4) & 3)) << 10 | (imm8 & 15) << 6;
}

/* ConditionHolds() */
static inline int
a64fp_cond(uint32_t cond, uint64_t pstate)
{
	const int n = (pstate >> 31) & 1, z = (pstate >> 30) & 1, cy = (pstate >> 29) & 1, v = (pstate >> 28) & 1;
	int r;

	switch (cond >> 1) {
	case 0: r = z; break;
	case 1: r = cy; break;
	case 2: r = n; break;
	case 3: r = v; break;
	case 4: r = cy && !z; break;
	case 5: r = n == v; break;
	case 6: r = n == v && !z; break;
	default: r = 1; break;
	}
	return ((cond & 1) && cond != 15) ? !r : r;
}

/* ---- the registers ----------------------------------------------------------------------------------------------- */

static inline uint32_t
a64fp_lane(const struct a64fp_regs *r, unsigned n, unsigned i)
{
	return (uint32_t)(r->v[n] >> (16 * i)) & 0xffff;
}

static inline uint32_t
a64fp_lane32(const struct a64fp_regs *r, unsigned n, unsigned i)
{
	return (uint32_t)(r->v[n] >> (32 * i));
}

static inline uint64_t
a64fp_xreg(const struct a64fp_regs *r, unsigned n)
{
	return n == 31 ? 0 : r->x[n];
}

static inline void
a64fp_setx(const struct a64fp_regs *r, unsigned d, uint64_t value)
{
	if (d != 31) {
		r->x[d] = value;
	}
}

/* the lanes of a result: 8 of a 128-bit register, 4 of a 64-bit one (its top half zeroed), 1 of a scalar */
static inline void
a64fp_setv(const struct a64fp_regs *r, unsigned d, const uint32_t *lane, unsigned lanes)
{
	__uint128_t v = 0;

	for (unsigned i = 0; i < lanes; i++) {
		v |= (__uint128_t)(lane[i] & 0xffff) << (16 * i);
	}
	r->v[d] = v;
}

/* ---- the instructions -------------------------------------------------------------------------------------------- */

/* the two-register misc. FP16 forms (vector and scalar): one lane; -1 where the encoding is none */
static int
a64fp_misc(struct a64fp_ctx *c, unsigned u, unsigned a, unsigned opc, int scalar, uint32_t h, uint32_t *out)
{
	const unsigned k = u << 6 | a << 5 | opc;
	const uint32_t zero = 0;

	switch (k) {
	case 0x18: case 0x19: case 0x38: case 0x39: case 0x58: case 0x59: case 0x79:
		if (scalar) {
			return -1;
		}
		/* FRINTN, FRINTM, FRINTP, FRINTZ, FRINTA, FRINTX, FRINTI */
		*out = a64fp_hrint(c, h, k == 0x18 ? 0 : k == 0x19 ? 2 : k == 0x38 ? 1 : k == 0x39 ? 3 : k == 0x58 ? 4 :
		    k == 0x59 ? 5 : 6);
		return 0;
	case 0x1a: case 0x1b: case 0x1c: case 0x3a: case 0x3b: case 0x5a: case 0x5b: case 0x5c: case 0x7a: case 0x7b:
		/* FCVTNS, FCVTMS, FCVTAS, FCVTPS, FCVTZS; the U forms */
		*out = (uint32_t)a64fp_h2i(c, h, (opc == 0x1a ? (a ? 1 : 0) : opc == 0x1b ? (a ? 3 : 2) : 4), u, 16, 0);
		return 0;
	case 0x1d: case 0x5d: {
		/* SCVTF, UCVTF of a 16-bit integer: exact in single */
		a64fp_mode(A64FP_HW(c));
		const uint32_t s = a64fp_i2s(u ? h : (uint32_t)(int32_t)(int16_t)h, (int)u);
		*out = a64fp_narrow_s(c, s);
		return 0;
	}
	case 0x2c: *out = a64fp_h2(c, A64FP_CMGT, h, zero); return 0;
	case 0x2d: *out = a64fp_h2(c, A64FP_CMEQ, h, zero); return 0;
	case 0x2e: *out = a64fp_h2(c, A64FP_CMGT, zero, h); return 0;
	case 0x6c: *out = a64fp_h2(c, A64FP_CMGE, h, zero); return 0;
	case 0x6d: *out = a64fp_h2(c, A64FP_CMGE, zero, h); return 0;
	case 0x2f: case 0x6f:
		if (scalar) {
			return -1;
		}
		*out = k == 0x2f ? h & 0x7fff : h ^ 0x8000;     /* FABS, FNEG */
		return 0;
	case 0x3d: *out = a64fp_hrecpe(c, h); return 0;
	case 0x7d: *out = a64fp_hrsqrte(c, h); return 0;
	case 0x3f:
		if (!scalar) {
			return -1;
		}
		*out = a64fp_hrecpx(c, h);
		return 0;
	case 0x7f:
		if (scalar) {
			return -1;
		}
		*out = a64fp_hsqrt(c, h);
		return 0;
	default:
		return -1;
	}
}

/* the three-same FP16 forms: the operation, or -1 (k: U, a, opcode) */
static int
a64fp_same(unsigned k, int scalar)
{
	static const signed char vector[32] = {
		/* U0 a0 */ A64FP_MAXNM, -2, A64FP_ADD, A64FP_MULX, A64FP_CMEQ, -1, A64FP_MAX, A64FP_RECPS,
		/* U0 a1 */ A64FP_MINNM, -3, A64FP_SUB, -1, -1, -1, A64FP_MIN, A64FP_RSQRTS,
		/* U1 a0 */ -4, -1, -5, A64FP_MUL, A64FP_CMGE, A64FP_ACGE, -6, A64FP_DIV,
		/* U1 a1 */ -7, -1, A64FP_ABD, -1, A64FP_CMGT, A64FP_ACGT, -8, -1,
	};
	const int op = vector[k];

	if (!scalar) {
		return op;
	}
	switch (op) {
	case A64FP_MULX: case A64FP_CMEQ: case A64FP_RECPS: case A64FP_RSQRTS: case A64FP_CMGE: case A64FP_ACGE:
	case A64FP_ABD: case A64FP_CMGT: case A64FP_ACGT:
		return op;
	default:
		return -1;
	}
}

/* the pairwise and reduction operations' (-4 FMAXNMP .. -8 FMINP in a64fp_same()'s table) */
static inline int
a64fp_pair_op(int code)
{
	switch (code) {
	case -4: return A64FP_MAXNM;
	case -5: return A64FP_ADD;
	case -6: return A64FP_MAX;
	case -7: return A64FP_MINNM;
	default: return A64FP_MIN;
	}
}

static uint32_t
a64fp_reduce(struct a64fp_ctx *c, int op, const uint32_t *e, unsigned n)
{
	if (n == 1) {
		return e[0];
	}
	const uint32_t hi = a64fp_reduce(c, op, e + n / 2, n / 2), lo = a64fp_reduce(c, op, e, n / 2);
	return a64fp_h2(c, op, lo, hi);
}

/* FMLAL, FMLSL and their 2 forms: single lanes += widened halves' products, one rounding (FPMulAddH) */
static void
a64fp_fmlal(struct a64fp_ctx *c, const struct a64fp_regs *r, unsigned q, unsigned part, int sub, unsigned d,
    unsigned n, unsigned m, int index)
{
	const unsigned lanes = q ? 4 : 2;
	uint32_t res[4];

	a64fp_mode(c->fpcr & (A64FP_RMODE | A64FP_DN | A64FP_FZ));
	for (unsigned e = 0; e < lanes; e++) {
		uint32_t hn = a64fp_lane(r, n, part * lanes + e);
		const uint32_t hm = index >= 0 ? a64fp_lane(r, m, (unsigned)index) : a64fp_lane(r, m, part * lanes + e);
		if (sub) {
			hn ^= 0x8000;
		}
		res[e] = a64fp_sfma(a64fp_lane32(r, d, e), a64fp_h2s(c, hn), a64fp_h2s(c, hm));
	}
	c->flags |= a64fp_flags();
	__uint128_t v = 0;
	for (unsigned e = 0; e < lanes; e++) {
		v |= (__uint128_t)res[e] << (32 * e);
	}
	r->v[d] = v;
}

static int
a64fp16_emulate(uint32_t insn, const struct a64fp_regs *r)
{
	struct a64fp_ctx ctx = { .fpcr = *r->fpcr, .flags = 0 }, *c = &ctx;
	const unsigned d = insn & 31, n = (insn >> 5) & 31, m = (insn >> 16) & 31;
	uint32_t out[8];

	if ((insn & 0x7fe0fc00u) == 0x1ee00000u) {
		/* to and from the general registers */
		const unsigned sf = insn >> 31, rmode = (insn >> 19) & 3, opc = (insn >> 16) & 7;
		const unsigned bits = sf ? 64 : 32;
		if (opc <= 1) {
			a64fp_setx(r, d, a64fp_h2i(c, a64fp_lane(r, n, 0), (int)rmode, (int)opc, bits, 0));
		} else if (rmode != 0) {
			return 0;
		} else if (opc <= 3) {
			const uint64_t x = a64fp_xreg(r, n);
			out[0] = a64fp_i2h(c, sf ? x : (opc == 3 ? (uint32_t)x : (uint64_t)(int64_t)(int32_t)x), opc == 3, 0);
			a64fp_setv(r, d, out, 1);
		} else if (opc <= 5) {
			a64fp_setx(r, d, a64fp_h2i(c, a64fp_lane(r, n, 0), 4, opc == 5, bits, 0));
		} else if (opc == 6) {
			a64fp_setx(r, d, a64fp_lane(r, n, 0));         /* FMOV Wd/Xd, Hn */
		} else {
			out[0] = (uint32_t)a64fp_xreg(r, n) & 0xffff;  /* FMOV Hd, Wn/Xn */
			a64fp_setv(r, d, out, 1);
		}
	} else if ((insn & 0xffe00000u) == 0x1ee00000u) {
		/* the scalar FP forms of a half (type 11) */
		const uint32_t hn = a64fp_lane(r, n, 0), hm = a64fp_lane(r, m, 0);

		if ((insn & 0x7c00) == 0x4000) {
			/* data-processing, one source */
			const unsigned opc = (insn >> 15) & 63;
			switch (opc) {
			case 0: out[0] = hn; break;
			case 1: out[0] = hn & 0x7fff; break;
			case 2: out[0] = hn ^ 0x8000; break;
			case 3: out[0] = a64fp_hsqrt(c, hn); break;
			case 8: case 9: case 10: case 11: case 12: case 14: case 15:
				out[0] = a64fp_hrint(c, hn, opc == 14 ? 5 : opc == 15 ? 6 : (int)(opc - 8));
				break;
			default:
				return 0;       /* (FCVT to single or double: ARMv8.0's own) */
			}
			a64fp_setv(r, d, out, 1);
		} else if ((insn & 0xc00) == 0x800) {
			/* data-processing, two sources */
			static const signed char ops[16] = {
				A64FP_MUL, A64FP_DIV, A64FP_ADD, A64FP_SUB, A64FP_MAX, A64FP_MIN, A64FP_MAXNM, A64FP_MINNM,
				A64FP_NMUL, -1, -1, -1, -1, -1, -1, -1,
			};
			const int op = ops[(insn >> 12) & 15];
			if (op < 0) {
				return 0;
			}
			out[0] = a64fp_h2(c, op, hn, hm);
			a64fp_setv(r, d, out, 1);
		} else if ((insn & 0xfc07) == 0x2000) {
			/* FCMP, FCMPE (with #0.0: Rm's field not read) */
			const uint32_t sn = a64fp_h2s(c, hn), sm = (insn & 8) ? 0 : a64fp_h2s(c, hm);
			a64fp_mode(A64FP_HW(c));
			const uint32_t nzcv = a64fp_scmp(sn, sm, (insn >> 4) & 1);
			c->flags |= a64fp_flags();
			*r->pstate = (*r->pstate & ~0xf0000000ull) | (nzcv & 0xf0000000u);
		} else if ((insn & 0x1fe0) == 0x1000) {
			out[0] = a64fp_imm8((insn >> 13) & 0xff);      /* FMOV, immediate */
			a64fp_setv(r, d, out, 1);
		} else if ((insn & 0xc00) == 0x400) {
			/* FCCMP, FCCMPE */
			if (a64fp_cond((insn >> 12) & 15, *r->pstate)) {
				const uint32_t sn = a64fp_h2s(c, hn), sm = a64fp_h2s(c, hm);
				a64fp_mode(A64FP_HW(c));
				const uint32_t nzcv = a64fp_scmp(sn, sm, (insn >> 4) & 1);
				c->flags |= a64fp_flags();
				*r->pstate = (*r->pstate & ~0xf0000000ull) | (nzcv & 0xf0000000u);
			} else {
				*r->pstate = (*r->pstate & ~0xf0000000ull) | (uint64_t)(insn & 15) << 28;
			}
		} else if ((insn & 0xc00) == 0xc00) {
			out[0] = a64fp_cond((insn >> 12) & 15, *r->pstate) ? hn : hm;  /* FCSEL */
			a64fp_setv(r, d, out, 1);
		} else {
			return 0;
		}
	} else if ((insn & 0xffc00000u) == 0x1fc00000u) {
		/* FMADD, FMSUB, FNMADD, FNMSUB */
		const unsigned o1 = (insn >> 21) & 1, o0 = (insn >> 15) & 1, ra = (insn >> 10) & 31;
		uint32_t ha = a64fp_lane(r, ra, 0), hn = a64fp_lane(r, n, 0);
		if (o1) {
			ha ^= 0x8000;
		}
		if (o0 != o1) {
			hn ^= 0x8000;
		}
		out[0] = a64fp_hfma(c, ha, hn, a64fp_lane(r, m, 0));
		a64fp_setv(r, d, out, 1);
	} else if ((insn & 0x7fe00000u) == 0x1ec00000u) {
		/* to and from fixed point */
		const unsigned sf = insn >> 31, rmode = (insn >> 19) & 3, opc = (insn >> 16) & 7, scale = (insn >> 10) & 63;
		const unsigned fbits = 64 - scale;
		if (!sf && scale < 32) {
			return 0;
		}
		if (rmode == 3 && opc <= 1) {
			a64fp_setx(r, d, a64fp_h2i(c, a64fp_lane(r, n, 0), 3, (int)opc, sf ? 64 : 32, fbits));
		} else if (rmode == 0 && (opc == 2 || opc == 3)) {
			const uint64_t x = a64fp_xreg(r, n);
			out[0] = a64fp_i2h(c, sf ? x : (opc == 3 ? (uint32_t)x : (uint64_t)(int64_t)(int32_t)x), opc == 3, fbits);
			a64fp_setv(r, d, out, 1);
		} else {
			return 0;
		}
	} else if ((insn & 0x9f60c400u) == 0x0e400400u || (insn & 0xdf60c400u) == 0x5e400400u) {
		/* three same (FP16), vector and scalar */
		const int scalar = (insn >> 28) & 1;
		const unsigned u = (insn >> 29) & 1, a = (insn >> 23) & 1, lanes = scalar ? 1 : ((insn >> 30) & 1) ? 8 : 4;
		const int op = a64fp_same(u << 4 | a << 3 | ((insn >> 11) & 7), scalar);
		if (op == -1) {
			return 0;
		}
		uint32_t e[16];
		for (unsigned i = 0; i < lanes; i++) {
			e[i] = a64fp_lane(r, n, i);
			e[lanes + i] = a64fp_lane(r, m, i);
		}
		for (unsigned i = 0; i < lanes; i++) {
			if (op == -2 || op == -3) {     /* FMLA, FMLS */
				out[i] = a64fp_hfma(c, a64fp_lane(r, d, i), op == -3 ? e[i] ^ 0x8000 : e[i], e[lanes + i]);
			} else if (op < 0) {            /* pairwise, of n's lanes and then m's */
				out[i] = a64fp_h2(c, a64fp_pair_op(op), e[2 * i], e[2 * i + 1]);
			} else {
				out[i] = a64fp_h2(c, op, e[i], e[lanes + i]);
			}
		}
		a64fp_setv(r, d, out, lanes);
	} else if ((insn & 0x9f7e0c00u) == 0x0e780800u || (insn & 0xdf7e0c00u) == 0x5e780800u) {
		/* two-register misc. (FP16), vector and scalar */
		const int scalar = (insn >> 28) & 1;
		const unsigned u = (insn >> 29) & 1, a = (insn >> 23) & 1, opc = (insn >> 12) & 31;
		const unsigned lanes = scalar ? 1 : ((insn >> 30) & 1) ? 8 : 4;
		for (unsigned i = 0; i < lanes; i++) {
			if (a64fp_misc(c, u, a, opc, scalar, a64fp_lane(r, n, i), &out[i]) < 0) {
				return 0;
			}
		}
		a64fp_setv(r, d, out, lanes);
	} else if ((insn & 0xfffffc00u) == 0x5e30c800u || (insn & 0xfffffc00u) == 0x5e30d800u ||
	    (insn & 0xfffffc00u) == 0x5e30f800u || (insn & 0xfffffc00u) == 0x5eb0c800u ||
	    (insn & 0xfffffc00u) == 0x5eb0f800u || (insn & 0xbffffc00u) == 0x0e30c800u ||
	    (insn & 0xbffffc00u) == 0x0e30f800u || (insn & 0xbffffc00u) == 0x0eb0c800u ||
	    (insn & 0xbffffc00u) == 0x0eb0f800u) {
		/* pairwise of two lanes (FMAXNMP, FADDP, FMAXP, FMINNMP, FMINP) and across the lanes (FMAXNMV .. FMINV) */
		const unsigned o1 = (insn >> 23) & 1, opc = (insn >> 12) & 31;
		const int op = opc == 0x0d ? A64FP_ADD : opc == 0x0c ? (o1 ? A64FP_MINNM : A64FP_MAXNM) :
		    (o1 ? A64FP_MIN : A64FP_MAX);
		const unsigned lanes = ((insn >> 28) & 1) ? 2 : ((insn >> 30) & 1) ? 8 : 4;
		uint32_t e[8];
		for (unsigned i = 0; i < lanes; i++) {
			e[i] = a64fp_lane(r, n, i);
		}
		out[0] = a64fp_reduce(c, op, e, lanes);
		a64fp_setv(r, d, out, 1);
	} else if ((insn & 0x9fc00400u) == 0x0f000000u || (insn & 0xdfc00400u) == 0x5f000000u) {
		/* by element (FP16): FMLA, FMLS, FMUL, FMULX; Rm is one of v0 .. v15 */
		const int scalar = (insn >> 28) & 1;
		const unsigned u = (insn >> 29) & 1, opc = (insn >> 12) & 15, lanes = scalar ? 1 : ((insn >> 30) & 1) ? 8 : 4;
		const unsigned index = ((insn >> 11) & 1) << 2 | ((insn >> 21) & 1) << 1 | ((insn >> 20) & 1);
		const uint32_t hm = a64fp_lane(r, m & 15, index);
		if (!((opc == 1 || opc == 5) && !u) && opc != 9) {
			return 0;
		}
		for (unsigned i = 0; i < lanes; i++) {
			const uint32_t hn = a64fp_lane(r, n, i);
			if (opc == 9) {
				out[i] = a64fp_h2(c, u ? A64FP_MULX : A64FP_MUL, hn, hm);
			} else {
				out[i] = a64fp_hfma(c, a64fp_lane(r, d, i), opc == 5 ? hn ^ 0x8000 : hn, hm);
			}
		}
		a64fp_setv(r, d, out, lanes);
	} else if ((insn & 0xbff8fc00u) == 0x0f00fc00u) {
		/* FMOV (vector, immediate) of halves */
		const uint32_t h = a64fp_imm8(((insn >> 11) & 0xe0) | ((insn >> 5) & 31));
		const unsigned lanes = ((insn >> 30) & 1) ? 8 : 4;
		for (unsigned i = 0; i < lanes; i++) {
			out[i] = h;
		}
		a64fp_setv(r, d, out, lanes);
	} else if (((insn & 0x9f800400u) == 0x0f000400u || (insn & 0xdf800400u) == 0x5f000400u) &&
	    ((insn >> 20) & 7) == 1 && (((insn >> 11) & 31) == 0x1c || ((insn >> 11) & 31) == 0x1f)) {
		/* SCVTF, UCVTF, FCVTZS, FCVTZU of halves and 16-bit fixed point (shift by immediate) */
		const int scalar = (insn >> 28) & 1;
		const unsigned u = (insn >> 29) & 1, fbits = 32 - ((insn >> 16) & 0x7f);
		const unsigned lanes = scalar ? 1 : ((insn >> 30) & 1) ? 8 : 4;
		for (unsigned i = 0; i < lanes; i++) {
			const uint32_t h = a64fp_lane(r, n, i);
			if (((insn >> 11) & 31) == 0x1f) {
				out[i] = (uint32_t)a64fp_h2i(c, h, 3, (int)u, 16, fbits);
			} else {
				const uint64_t x = u ? h : (uint64_t)(int64_t)(int16_t)h;
				out[i] = a64fp_i2h(c, x, (int)u, fbits);
			}
		}
		a64fp_setv(r, d, out, lanes);
	} else if ((insn & 0xbf60fc00u) == 0x0e20ec00u || (insn & 0xbf60fc00u) == 0x2e20cc00u) {
		/* FMLAL, FMLSL (vector): halves of n and m, part 0 or 1 */
		a64fp_fmlal(c, r, (insn >> 30) & 1, (insn >> 29) & 1, (insn >> 23) & 1, d, n, m, -1);
	} else if ((insn & 0x9fc03400u) == 0x0f800000u && ((insn >> 29) & 1) == ((insn >> 15) & 1)) {
		/* FMLAL, FMLSL (by element; U, the 2 forms, is the opcode's top bit too) */
		const unsigned index = ((insn >> 11) & 1) << 2 | ((insn >> 21) & 1) << 1 | ((insn >> 20) & 1);
		a64fp_fmlal(c, r, (insn >> 30) & 1, (insn >> 29) & 1, (insn >> 14) & 1, d, n, m & 15, (int)index);
	} else {
		return 0;
	}
	*r->fpsr |= c->flags;
	return 1;
}

#endif /* A64FP16_H */
