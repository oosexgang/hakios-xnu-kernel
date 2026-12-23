/*
 * Darwin arch/um: the SIMD instructions after ARMv8.0 that every Apple processor iOS 27 runs on has and an ARMv8.0 core
 * lacks, besides the half-precision ones (a64fp16.h), done in the process when one traps (the stub's SIGILL, stub.c,
 * after a64fp16.h). iOS 27's dyld cache has them, and as every processor it runs on has them a library need not ask:
 *
 *   FCMA (ARMv8.3)      FCADD, FCMLA (vector and by element) of halves, singles and doubles: libBLAS's complex
 *                       arithmetic, 25 thousand of them. Each lane is the processor's own single- or double-precision
 *                       addition or fused multiply-add under the thread's FPCR, a half's a64fp16.h's.
 *   DotProd             SDOT, UDOT (vector and by element): WebCore's, the AV1 encoder's.
 *   RDM (ARMv8.1)       SQRDMLAH, SQRDMLSH (vector, scalar, by element): the audio codecs'.
 *   SHA-512, SHA-3      SHA512H, SHA512H2, SHA512SU0, SHA512SU1, EOR3, BCAX, RAX1, XAR: corecrypto's, dyld's.
 *   JSCVT (ARMv8.3)     FJCVTZS: a double to a 32-bit integer as JavaScript has it (toward zero, modulo 2^32), Z set
 *                       where it is that integer exactly. JavaScriptCore's (991 of them) and WebCore's (139): WebKit's
 *                       JSValue of a double is the instruction and a CSET of Z, asked of no processor; the Cortex-A55
 *                       and A78 lack it too. The kernel does it where the stub does not (osfmk/arm64/a64emu.c, from
 *                       its undefined instruction), a trip there and back; here it is done in the process, with the
 *                       FPSR's flags the kernel's leaves out.
 *
 * As the ARM ARM's pseudocode has them. a64simd_emulate(insn, regs): 1 done (the caller moves the PC past it), 0 not
 * one of these.
 */
#ifndef A64SIMD_H
#define A64SIMD_H

#include "a64fp16.h"

#define A64SIMD_QC      (1u << 27)

static inline uint64_t
a64simd_elem(const struct a64fp_regs *r, unsigned n, unsigned i, unsigned esize)
{
	const __uint128_t v = r->v[n] >> (esize * i);

	return esize == 64 ? (uint64_t)v : (uint64_t)v & ((1ull << esize) - 1);
}

static inline void
a64simd_set(__uint128_t *v, unsigned i, unsigned esize, uint64_t x)
{
	const __uint128_t mask = esize == 64 ? (__uint128_t)~0ull : (__uint128_t)((1ull << esize) - 1);

	*v = (*v & ~(mask << (esize * i))) | ((__uint128_t)x & mask) << (esize * i);
}

static inline int64_t
a64simd_sext(uint64_t x, unsigned bits)
{
	return bits == 64 ? (int64_t)x : (int64_t)(x << (64 - bits)) >> (64 - bits);
}

static inline uint64_t
a64simd_ror(uint64_t x, unsigned n)
{
	return n == 0 ? x : x >> n | x << (64 - n);
}

/* ---- FCMA ---------------------------------------------------------------------------------------------------------- */

static inline uint64_t
a64fp_dadd(uint64_t a, uint64_t b)
{
	uint64_t r;

	__asm__ volatile (A64FP_ASM "fmov d0, %1\n\tfmov d1, %2\n\tfadd d0, d0, d1\n\tfmov %0, d0"
	    : "=r"(r) : "r"(a), "r"(b) : "v0", "v1", "memory");
	return r;
}

/* FPAdd() and FPMulAdd() (a + n * m) of the element size's, the thread's FPCR */
static uint64_t
a64simd_fadd(struct a64fp_ctx *c, unsigned esize, uint64_t a, uint64_t b)
{
	uint64_t x;

	if (esize == 16) {
		return a64fp_h2(c, A64FP_ADD, (uint32_t)a, (uint32_t)b);
	}
	a64fp_mode(c->fpcr & (A64FP_RMODE | A64FP_DN | A64FP_FZ));
	x = esize == 32 ? a64fp_sadd((uint32_t)a, (uint32_t)b) : a64fp_dadd(a, b);
	c->flags |= a64fp_flags();
	return x;
}

static uint64_t
a64simd_fma(struct a64fp_ctx *c, unsigned esize, uint64_t a, uint64_t n, uint64_t m)
{
	uint64_t x;

	if (esize == 16) {
		return a64fp_hfma(c, (uint32_t)a, (uint32_t)n, (uint32_t)m);
	}
	a64fp_mode(c->fpcr & (A64FP_RMODE | A64FP_DN | A64FP_FZ));
	x = esize == 32 ? a64fp_sfma((uint32_t)a, (uint32_t)n, (uint32_t)m) : a64fp_dfma(a, n, m);
	c->flags |= a64fp_flags();
	return x;
}

/* FPNeg(): the sign changed, a NaN's too */
static inline uint64_t
a64simd_fneg(uint64_t x, unsigned esize)
{
	return x ^ 1ull << (esize - 1);
}

/* FCADD (rot: 0 #90, 1 #270) */
static void
a64simd_fcadd(struct a64fp_ctx *c, const struct a64fp_regs *r, unsigned esize, unsigned datasize, unsigned rot,
    unsigned d, unsigned n, unsigned m)
{
	__uint128_t v = 0;

	for (unsigned e = 0; e < datasize / esize / 2; e++) {
		uint64_t e1 = a64simd_elem(r, m, 2 * e + 1, esize), e3 = a64simd_elem(r, m, 2 * e, esize);
		if (rot) {
			e3 = a64simd_fneg(e3, esize);
		} else {
			e1 = a64simd_fneg(e1, esize);
		}
		a64simd_set(&v, 2 * e, esize, a64simd_fadd(c, esize, a64simd_elem(r, n, 2 * e, esize), e1));
		a64simd_set(&v, 2 * e + 1, esize, a64simd_fadd(c, esize, a64simd_elem(r, n, 2 * e + 1, esize), e3));
	}
	r->v[d] = v;    /* (the lanes past datasize's zero) */
}

/* FCMLA (rot: 0 #0, 1 #90, 2 #180, 3 #270); index < 0 the vector form, else Vm's pair index's for every pair */
static void
a64simd_fcmla(struct a64fp_ctx *c, const struct a64fp_regs *r, unsigned esize, unsigned datasize, unsigned rot,
    unsigned d, unsigned n, unsigned m, int index)
{
	__uint128_t v = 0;

	for (unsigned e = 0; e < datasize / esize / 2; e++) {
		const unsigned pm = index >= 0 ? (unsigned)index : e;
		const uint64_t mr = a64simd_elem(r, m, 2 * pm, esize), mi = a64simd_elem(r, m, 2 * pm + 1, esize);
		const uint64_t nr = a64simd_elem(r, n, 2 * e, esize), ni = a64simd_elem(r, n, 2 * e + 1, esize);
		uint64_t e1, e2, e3, e4;

		switch (rot) {
		case 0: e1 = mr; e2 = nr; e3 = mi; e4 = nr; break;
		case 1: e1 = a64simd_fneg(mi, esize); e2 = ni; e3 = mr; e4 = ni; break;
		case 2: e1 = a64simd_fneg(mr, esize); e2 = nr; e3 = a64simd_fneg(mi, esize); e4 = nr; break;
		default: e1 = mi; e2 = ni; e3 = a64simd_fneg(mr, esize); e4 = ni; break;
		}
		a64simd_set(&v, 2 * e, esize, a64simd_fma(c, esize, a64simd_elem(r, d, 2 * e, esize), e2, e1));
		a64simd_set(&v, 2 * e + 1, esize, a64simd_fma(c, esize, a64simd_elem(r, d, 2 * e + 1, esize), e4, e3));
	}
	r->v[d] = v;    /* (the lanes past datasize's zero) */
}

/* ---- RDM ----------------------------------------------------------------------------------------------------------- */

/* SQRDMLAH, SQRDMLSH of elements: d +- 2 * n * m, rounded, the high half, saturated (QC) */
static uint64_t
a64simd_sqrdmlah(uint32_t *flags, unsigned esize, int sub, uint64_t d, uint64_t n, uint64_t m)
{
	const __int128 prod = 2 * (__int128)a64simd_sext(n, esize) * a64simd_sext(m, esize);
	__int128 acc = ((__int128)a64simd_sext(d, esize) << esize) + (sub ? -prod : prod) + ((__int128)1 << (esize - 1));
	const int64_t hi = (int64_t)(1ull << (esize - 1)) - 1, lo = -hi - 1;

	acc >>= esize;
	if (acc > hi) {
		*flags |= A64SIMD_QC;
		acc = hi;
	} else if (acc < lo) {
		*flags |= A64SIMD_QC;
		acc = lo;
	}
	return (uint64_t)acc;
}

/* ---- JSCVT ---------------------------------------------------------------------------------------------------------- */

#define A64FP_IDC       0x80u

/*
 * FJCVTZS's result and its Z, the FPSR's flags raised into *flags: the ARM ARM's FPToFixedJS(), in integers. A NaN or an
 * infinity is 0 and invalid; a value whose integer part is outside the 32 bits is that part modulo 2^32 and invalid
 * (not inexact too); one with a fraction is inexact. Z is 0 for any of these, for -0, and for a denormal (flushed with
 * FPCR.FZ: IDC raised, and 0 as -0 or a zero whose fraction is not one is not exactly 0).
 */
static uint32_t
a64simd_jcvt(uint64_t bits, uint32_t fpcr, uint32_t *flags, unsigned *z)
{
	const unsigned sign = (unsigned)(bits >> 63), e = (unsigned)(bits >> 52) & 0x7ff;
	const uint64_t frac = bits & ((1ull << 52) - 1);

	*z = 0;
	if (e == 0x7ff) {
		*flags |= A64FP_IOC;
		return 0;
	}
	if (e == 0 && (frac == 0 || (fpcr & A64FP_FZ))) {
		if (frac != 0) {
			*flags |= A64FP_IDC;
		}
		*z = frac == 0 && !sign;
		return 0;
	}
	/* |x| = m * 2^(sh): its integer part (the low 64 bits of it where sh >= 0) and whether a fraction is left */
	const uint64_t m = e != 0 ? frac | 1ull << 52 : frac;
	const int sh = (e != 0 ? (int)e : 1) - 1075;
	uint64_t part;
	int fraction, outside;

	if (sh >= 0) {
		part = sh >= 64 ? 0 : m << sh;
		fraction = 0;
		outside = 1;            /* (at least 2^52) */
	} else {
		const unsigned rs = (unsigned)-sh;
		part = rs >= 64 ? 0 : m >> rs;
		fraction = rs >= 64 ? m != 0 : (m & ((1ull << rs) - 1)) != 0;
		outside = part > (sign ? 0x80000000ull : 0x7fffffffull);
	}
	if (outside) {
		*flags |= A64FP_IOC;
	} else if (fraction) {
		*flags |= A64FP_IXC;
	} else {
		*z = 1;
	}
	return sign ? 0u - (uint32_t)part : (uint32_t)part;
}

/* ---- the instructions ---------------------------------------------------------------------------------------------- */

static int
a64simd_emulate(uint32_t insn, const struct a64fp_regs *r)
{
	struct a64fp_ctx ctx = { .fpcr = *r->fpcr, .flags = 0 }, *c = &ctx;
	const unsigned d = insn & 31, n = (insn >> 5) & 31, m = (insn >> 16) & 31, size = (insn >> 22) & 3;
	const unsigned q = (insn >> 30) & 1, datasize = q ? 128 : 64;

	if ((insn & 0xfffffc00u) == 0x1e7e0000u) {
		/* FJCVTZS Wd, Dn: NZCV 0Z00, Wd zero-extended (WZR: discarded) */
		unsigned z;
		const uint32_t w = a64simd_jcvt((uint64_t)r->v[n], c->fpcr, &c->flags, &z);
		if (d != 31) {
			r->x[d] = w;
		}
		*r->pstate = (*r->pstate & ~0xf0000000ull) | (uint64_t)z << 30;
	} else if ((insn & 0xbf20ec00u) == 0x2e00e400u || (insn & 0xbf20e400u) == 0x2e00c400u) {
		/* FCADD, FCMLA (vector) */
		if (size == 0 || (size == 3 && !q)) {
			return 0;
		}
		const unsigned esize = 8u << size;
		if (((insn >> 13) & 1) != 0) {
			a64simd_fcadd(c, r, esize, datasize, (insn >> 12) & 1, d, n, m);
		} else {
			a64simd_fcmla(c, r, esize, datasize, (insn >> 11) & 3, d, n, m, -1);
		}
	} else if ((insn & 0xbf009400u) == 0x2f001000u) {
		/* FCMLA (by element): halves (index H:L) and singles (index H, of a 128-bit register) */
		const unsigned h = (insn >> 11) & 1, l = (insn >> 21) & 1;
		int index;
		if (size == 1) {
			if (h && !q) {
				return 0;
			}
			index = (int)(h << 1 | l);
		} else if (size == 2) {
			if (l || !q) {
				return 0;
			}
			index = (int)h;
		} else {
			return 0;
		}
		a64simd_fcmla(c, r, 8u << size, datasize, (insn >> 13) & 3, d, n, m, index);
	} else if ((insn & 0x9fe0fc00u) == 0x0e809400u || (insn & 0x9fc0f400u) == 0x0f80e000u) {
		/* SDOT, UDOT (vector; by element: Vm's 4 bytes H:L's for every lane) */
		const int uns = (insn >> 29) & 1, by_element = (insn >> 24) & 1;
		const unsigned index = ((insn >> 11) & 1) << 1 | ((insn >> 21) & 1);
		__uint128_t v = 0;
		for (unsigned e = 0; e < datasize / 32; e++) {
			uint32_t acc = (uint32_t)a64simd_elem(r, d, e, 32);
			for (unsigned i = 0; i < 4; i++) {
				const uint64_t bn = a64simd_elem(r, n, 4 * e + i, 8);
				const uint64_t bm = a64simd_elem(r, m, 4 * (by_element ? index : e) + i, 8);
				acc += uns ? (uint32_t)(bn * bm) : (uint32_t)(a64simd_sext(bn, 8) * a64simd_sext(bm, 8));
			}
			a64simd_set(&v, e, 32, acc);
		}
		r->v[d] = v;    /* (the lanes past datasize's zero) */
	} else if ((insn & 0xbf20f400u) == 0x2e008400u || (insn & 0xff20f400u) == 0x7e008400u ||
	    (insn & 0xbf00d400u) == 0x2f00d000u || (insn & 0xff00d400u) == 0x7f00d000u) {
		/* SQRDMLAH, SQRDMLSH: vector, scalar, by element (vector and scalar) */
		const int scalar = (insn >> 28) & 1, by_element = (insn >> 24) & 1;
		const int sub = by_element ? (insn >> 13) & 1 : (insn >> 11) & 1;
		if (size != 1 && size != 2) {
			return 0;
		}
		const unsigned esize = 8u << size, lanes = scalar ? 1 : datasize / esize;
		unsigned mreg = m, index = 0;
		if (by_element) {
			const unsigned h = (insn >> 11) & 1, l = (insn >> 21) & 1, mb = (insn >> 20) & 1;
			index = size == 1 ? h << 2 | l << 1 | mb : h << 1 | l;
			mreg = size == 1 ? m & 15 : m;
		}
		__uint128_t v = 0;
		for (unsigned e = 0; e < lanes; e++) {
			a64simd_set(&v, e, esize, a64simd_sqrdmlah(&c->flags, esize, sub, a64simd_elem(r, d, e, esize),
			    a64simd_elem(r, n, e, esize), a64simd_elem(r, mreg, by_element ? index : e, esize)));
		}
		r->v[d] = v;
	} else if ((insn & 0xffe0f000u) == 0xce608000u && ((insn >> 10) & 3) != 3) {
		/* SHA512H, SHA512H2, SHA512SU1 */
		const uint64_t x0 = (uint64_t)r->v[n], x1 = (uint64_t)(r->v[n] >> 64);
		const uint64_t y0 = (uint64_t)r->v[m], y1 = (uint64_t)(r->v[m] >> 64);
		const uint64_t w0 = (uint64_t)r->v[d], w1 = (uint64_t)(r->v[d] >> 64);
		uint64_t t0, t1;
		switch ((insn >> 10) & 3) {
		case 0: {       /* SHA512H */
			t1 = (y1 & x0) ^ (~y1 & x1);
			t1 += (a64simd_ror(y1, 14) ^ a64simd_ror(y1, 18) ^ a64simd_ror(y1, 41)) + w1;
			const uint64_t tmp = t1 + y0;
			t0 = (tmp & y1) ^ (~tmp & x0);
			t0 += (a64simd_ror(tmp, 14) ^ a64simd_ror(tmp, 18) ^ a64simd_ror(tmp, 41)) + w0;
			break;
		}
		case 1:         /* SHA512H2 */
			t1 = (x0 & y1) ^ (x0 & y0) ^ (y1 & y0);
			t1 += (a64simd_ror(y0, 28) ^ a64simd_ror(y0, 34) ^ a64simd_ror(y0, 39)) + w1;
			t0 = (t1 & y0) ^ (t1 & y1) ^ (y1 & y0);
			t0 += (a64simd_ror(t1, 28) ^ a64simd_ror(t1, 34) ^ a64simd_ror(t1, 39)) + w0;
			break;
		default:        /* SHA512SU1 */
			t1 = w1 + (a64simd_ror(x1, 19) ^ a64simd_ror(x1, 61) ^ (x1 >> 6)) + y1;
			t0 = w0 + (a64simd_ror(x0, 19) ^ a64simd_ror(x0, 61) ^ (x0 >> 6)) + y0;
			break;
		}
		r->v[d] = (__uint128_t)t1 << 64 | t0;
	} else if ((insn & 0xfffffc00u) == 0xcec08000u) {
		/* SHA512SU0 */
		const uint64_t x0 = (uint64_t)r->v[n];
		const uint64_t w0 = (uint64_t)r->v[d], w1 = (uint64_t)(r->v[d] >> 64);
		const uint64_t t0 = w0 + (a64simd_ror(w1, 1) ^ a64simd_ror(w1, 8) ^ (w1 >> 7));
		const uint64_t t1 = w1 + (a64simd_ror(x0, 1) ^ a64simd_ror(x0, 8) ^ (x0 >> 7));
		r->v[d] = (__uint128_t)t1 << 64 | t0;
	} else if ((insn & 0xffc08000u) == 0xce000000u) {
		/* EOR3, BCAX (Va in bits 14:10) */
		const __uint128_t a = r->v[(insn >> 10) & 31];
		r->v[d] = (insn >> 21) & 1 ? r->v[n] ^ (r->v[m] & ~a) : r->v[n] ^ r->v[m] ^ a;
	} else if ((insn & 0xffe0fc00u) == 0xce608c00u) {
		/* RAX1 */
		const uint64_t lo = (uint64_t)r->v[n] ^ a64simd_ror((uint64_t)r->v[m], 63);
		const uint64_t hi = (uint64_t)(r->v[n] >> 64) ^ a64simd_ror((uint64_t)(r->v[m] >> 64), 63);
		r->v[d] = (__uint128_t)hi << 64 | lo;
	} else if ((insn & 0xffe00000u) == 0xce800000u) {
		/* XAR */
		const unsigned imm6 = (insn >> 10) & 63;
		const __uint128_t x = r->v[n] ^ r->v[m];
		r->v[d] = (__uint128_t)a64simd_ror((uint64_t)(x >> 64), imm6) << 64 | a64simd_ror((uint64_t)x, imm6);
	} else {
		return 0;
	}
	*r->fpsr |= c->flags;
	return 1;
}

#endif /* A64SIMD_H */
