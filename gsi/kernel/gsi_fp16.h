/*
 * ARMv8.2's half-precision arithmetic (FEAT_FP16) as ARMv8.0's code: a trampoline that a branch in the instruction's
 * place goes to, as gsi_lse.h's for the atomics. iOS 27's shared cache has some 78 thousand of them -- CoreGraphics',
 * vImage's, QuartzCore's, RenderBox's, VideoToolbox's, libBNNS's -- and a Cortex-A53, A72 or A73 has none: each is a
 * trap the stub answers (gsi/stub/a64fp16.h), some microseconds a time. A loop of pixels in halves, a few of them
 * a pixel, kept SpringBoard and iconservicesagent at nine tenths of their time in the stub's signal on the Galaxy M21,
 * and a quarter of the whole machine.
 *
 * The halves are widened to the precision ARMv8.0 has, the operation done there, and the result narrowed to a half
 * under the thread's FPCR -- as a64fp16.h does it, which is the reason it is the same:
 *
 *   - a scalar instruction in double (FCVT Dd, Hn, which is ARMv8.0's, then the instruction's own of doubles, then
 *     FCVT Hd, Dn). A sum, difference, product, quotient or square root of halves rounded to double and then to half is
 *     the one rounded once (53 >= 2 * 11 + 2); a fused multiply-add's exact result has at most 53 bits wherever its
 *     rounding to half depends on them (the product has 22, and an addend 2^31 times smaller than it, or it than the
 *     addend, is below the half's rounding bit: the result is either within half range and exact in double or
 *     overflows both ways);
 *   - a vector one in single, four lanes at a time (FCVTL, the instruction's single-precision form, FCVTN or XTN):
 *     24 >= 2 * 11 + 2 for the sum, difference, product, quotient and square root, and two directed roundings the same
 *     way are one; a fused one (FMLA, FMLS, FRECPS, FRSQRTS) in double, two lanes at a time, narrowed to single by
 *     FCVTXN (round to odd: 24 >= 11 + 2) and then to half;
 *   - FMOV, FABS, FNEG, FCSEL of halves, the vector FMOV of an immediate, move bits, as the instructions do: no
 *     rounding, no flags, a NaN's bits as they were;
 *   - the flags are those of the widening (IOC for a signalling NaN, as the instruction raises), the operation and the
 *     narrowing (IXC, OFC, UFC, which finds a tiny inexact result).
 *
 * What differs from the instruction, documented: a signalling NaN is made a quiet one as it is widened -- IOC raised, as
 * the instruction raises it -- so that where an instruction treats it otherwise than a quiet NaN beyond that, the
 * trampoline does as for a quiet one: the NaN an operation of two NaNs gives where the signalling one is not the first
 * (the quiet first's payload, not the signalling's), FMAXNM's and FMINNM's of a signalling NaN and a number (the number,
 * not the NaN); and FCCMP's comparison not made, whose IOC for a signalling NaN is raised all the same. FPCR.FZ16 is not
 * honoured (a half denormal is not flushed): Darwin's threads run with it clear -- nothing of its sets it. FPCR.FZ is
 * (a widened half is never a single's or double's denormal, nor a narrowed result before it is a half).
 *
 * Left as traps: the conversions to signed halves' integers (FCVT*S of lanes, whose saturation raises IOC where a
 * narrowing would raise QC), the estimates (FRECPE, FRSQRTE, FRECPX), the pairwise and across-lanes reductions to a
 * scalar, the conversions of fixed point, FMLAL -- none of them where the machine was seen to spend its time.
 *
 * The registers a trampoline works with are vector registers none of the instruction's, kept below the red zone (Darwin's
 * 128 bytes below sp) and given back, as gsi_lse.h keeps its own; NZCV is not touched but by the comparisons that set it.
 *
 * gsi_fp16_kind(insn): whether insn is one done here. gsi_fp16_tramp(insn, site, at, out): its trampoline at `at`, its
 * words in out[GSI_LSE_WORDS], their number; 0 if it is not one, or the branch back cannot reach. (Included by
 * gsi_lse.h, whose helpers it uses.)
 */
#ifndef GSI_FP16_H
#define GSI_FP16_H

/* --- the encodings ---------------------------------------------------------------------------------------------- */

#define GSI_FP16_FTYPE          (3u << 22)              /* a scalar FP instruction's type: 0 single, 1 double, 3 half */

static inline uint32_t gsi_fp16_as_double(uint32_t insn) { return (insn & ~GSI_FP16_FTYPE) | 1u << 22; }
static inline uint32_t gsi_fp16_as_single(uint32_t insn) { return insn & ~GSI_FP16_FTYPE; }
/* the registers' fields: Rd (and Rt), Rn, Rm, Ra */
static inline uint32_t gsi_fp16_rd(uint32_t insn, unsigned r) { return (insn & ~31u) | r; }
static inline uint32_t gsi_fp16_rn(uint32_t insn, unsigned r) { return (insn & ~(31u << 5)) | r << 5; }
static inline uint32_t gsi_fp16_rm(uint32_t insn, unsigned r) { return (insn & ~(31u << 16)) | r << 16; }
static inline uint32_t gsi_fp16_ra(uint32_t insn, unsigned r) { return (insn & ~(31u << 10)) | r << 10; }

static inline uint32_t gsi_fp16_fcvt_dh(unsigned d, unsigned n) { return 0x1ee2c000u | n << 5 | d; }    /* FCVT Dd, Hn */
static inline uint32_t gsi_fp16_fcvt_hd(unsigned d, unsigned n) { return 0x1e63c000u | n << 5 | d; }    /* FCVT Hd, Dn */
static inline uint32_t gsi_fp16_fcvt_hs(unsigned d, unsigned n) { return 0x1e23c000u | n << 5 | d; }    /* FCVT Hd, Sn */
static inline uint32_t gsi_fp16_fcvt_sh(unsigned d, unsigned n) { return 0x1ee24000u | n << 5 | d; }    /* FCVT Sd, Hn */
/* DUP Hd, Vn.H[0] (MOV): the half, the rest of the register zero */
static inline uint32_t gsi_fp16_dup_h(unsigned d, unsigned n) { return 0x5e020400u | n << 5 | d; }
/* DUP Vd.4H/8H, Vn.H[i] */
static inline uint32_t gsi_fp16_dup_lanes(bool q, unsigned d, unsigned n, unsigned i)
{
	return 0x0e000400u | (q ? 1u << 30 : 0u) | ((i << 2) | 2u) << 16 | n << 5 | d;
}
/* FCVTL(2) Vd.4S, Vn.4H(8H); FCVTL(2) Vd.2D, Vn.2S(4S); FCVTN(2) Vd.4H(8H), Vn.4S; FCVTXN(2) Vd.2S(4S), Vn.2D;
 * XTN(2) Vd.4H(8H), Vn.4S */
static inline uint32_t gsi_fp16_fcvtl(bool hi, unsigned d, unsigned n) { return (hi ? 0x4e217800u : 0x0e217800u) | n << 5 | d; }
static inline uint32_t gsi_fp16_fcvtl_d(bool hi, unsigned d, unsigned n) { return (hi ? 0x4e617800u : 0x0e617800u) | n << 5 | d; }
static inline uint32_t gsi_fp16_fcvtn(bool hi, unsigned d, unsigned n) { return (hi ? 0x4e216800u : 0x0e216800u) | n << 5 | d; }
static inline uint32_t gsi_fp16_fcvtxn(bool hi, unsigned d, unsigned n) { return (hi ? 0x6e616800u : 0x2e616800u) | n << 5 | d; }
static inline uint32_t gsi_fp16_xtn(bool hi, unsigned d, unsigned n) { return (hi ? 0x4e612800u : 0x0e612800u) | n << 5 | d; }
/* SXTL(2)/UXTL(2) Vd.4S, Vn.4H(8H) (SSHLL/USHLL #0) */
static inline uint32_t gsi_fp16_xtl(bool u, bool hi, unsigned d, unsigned n)
{
	return 0x0f10a400u | (u ? 1u << 29 : 0u) | (hi ? 1u << 30 : 0u) | n << 5 | d;
}
/* MOV Vd.16B/8B, Vn (ORR) */
static inline uint32_t gsi_fp16_mov(bool q, unsigned d, unsigned n) { return (q ? 0x4ea01c00u : 0x0ea01c00u) | n << 16 | n << 5 | d; }
/* EOR Vd.16B/8B, Vn, Vm */
static inline uint32_t gsi_fp16_eor(bool q, unsigned d, unsigned n, unsigned m) { return (q ? 0x6e201c00u : 0x2e201c00u) | m << 16 | n << 5 | d; }
/* the immediate forms of 16-bit lanes: MOVI (op 0, cmode 10x0), ORR (op 0, cmode 10x1), BIC (op 1, cmode 10x1) of
 * imm8, LSL 8 where shifted */
static inline uint32_t
gsi_fp16_imm16(bool q, bool op, unsigned cmode, unsigned d, unsigned imm8)
{
	return 0x0f000400u | (q ? 1u << 30 : 0u) | (op ? 1u << 29 : 0u) | (imm8 >> 5) << 16 | cmode << 12 |
	       (imm8 & 31u) << 5 | d;
}
/* UMOV Wd, Vn.H[0] */
static inline uint32_t gsi_fp16_umov_h(unsigned d, unsigned n) { return 0x0e023c00u | n << 5 | d; }
/* FMOV Sd, Wn */
static inline uint32_t gsi_fp16_fmov_sw(unsigned d, unsigned n) { return 0x1e270000u | n << 5 | d; }
/* the vector registers' frame below the red zone: STP and LDP of Q registers, pre- and post-indexed or at an offset */
static inline uint32_t gsi_fp16_stpq_pre(unsigned a, unsigned b, int off) { return 0xad800000u | ((uint32_t)(off / 16) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static inline uint32_t gsi_fp16_stpq(unsigned a, unsigned b, int off) { return 0xad000000u | ((uint32_t)(off / 16) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static inline uint32_t gsi_fp16_ldpq(unsigned a, unsigned b, int off) { return 0xad400000u | ((uint32_t)(off / 16) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static inline uint32_t gsi_fp16_ldpq_post(unsigned a, unsigned b, int off) { return 0xacc00000u | ((uint32_t)(off / 16) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }

/* --- the vector registers of a trampoline ------------------------------------------------------------------------ */

/* want (an even number) of them, none of those in `used`: from v16 up, then v0 up */
static inline unsigned
gsi_fp16_temps(unsigned want, uint32_t used, unsigned *tmp)
{
	unsigned got = 0;

	for (unsigned i = 0; i < 32 && got < want; i++) {
		const unsigned r = (i + 16) & 31;
		if (!(used & (1u << r))) {
			tmp[got++] = r;
		}
	}
	return got;
}

static inline unsigned
gsi_fp16_frame(unsigned nt)
{
	return GSI_LSE_RED + 16 * nt;
}

static inline unsigned
gsi_fp16_save(uint32_t *w, unsigned k, const unsigned *tmp, unsigned nt)
{
	w[k++] = gsi_fp16_stpq_pre(tmp[0], tmp[1], -(int)gsi_fp16_frame(nt));
	for (unsigned i = 2; i < nt; i += 2) {
		w[k++] = gsi_fp16_stpq(tmp[i], tmp[i + 1], 16 * (int)i);
	}
	return k;
}

static inline unsigned
gsi_fp16_restore(uint32_t *w, unsigned k, const unsigned *tmp, unsigned nt)
{
	for (unsigned i = 2; i < nt; i += 2) {
		w[k++] = gsi_fp16_ldpq(tmp[i], tmp[i + 1], 16 * (int)i);
	}
	w[k++] = gsi_fp16_ldpq_post(tmp[0], tmp[1], (int)gsi_fp16_frame(nt));
	return k;
}

/* --- which they are ----------------------------------------------------------------------------------------------- */

enum {
	GSI_FP16_NONE,
	GSI_FP16_S_CONV,        /* FCVT*, SCVTF, UCVTF, FMOV between a half and a general register */
	GSI_FP16_S_1SRC,        /* FMOV, FABS, FNEG, FSQRT, FRINT* */
	GSI_FP16_S_CMP,         /* FCMP, FCMPE */
	GSI_FP16_S_IMM,         /* FMOV Hd, #imm */
	GSI_FP16_S_CCMP,        /* FCCMP, FCCMPE */
	GSI_FP16_S_2SRC,        /* FMUL, FDIV, FADD, FSUB, FMAX, FMIN, FMAXNM, FMINNM, FNMUL */
	GSI_FP16_S_CSEL,        /* FCSEL */
	GSI_FP16_S_3SRC,        /* FMADD, FMSUB, FNMADD, FNMSUB */
	GSI_FP16_S_ICVT,        /* SCVTF, UCVTF Hd, Hn (of a 16-bit integer) */
	GSI_FP16_V_3SAME,
	GSI_FP16_V_ELEM,        /* FMLA, FMLS, FMUL, FMULX by element */
	GSI_FP16_V_2MISC,
	GSI_FP16_V_IMM,         /* FMOV Vd.4H/8H, #imm */
};

/* (of the vector instructions of three registers: how each is done in single) */
enum { GSI_FP16_PLAIN = 1, GSI_FP16_COMPARE, GSI_FP16_PAIRWISE, GSI_FP16_FUSED };

static inline int
gsi_fp16_3same_kind(uint32_t insn)
{
	const unsigned u = (insn >> 29) & 1, a = (insn >> 23) & 1, op = (insn >> 11) & 7;

	switch (u << 4 | a << 3 | op) {
	case 0x00: case 0x02: case 0x03: case 0x06:            /* FMAXNM, FADD, FMULX, FMAX */
	case 0x08: case 0x0a: case 0x0e:                        /* FMINNM, FSUB, FMIN */
	case 0x13: case 0x17: case 0x1a:                        /* FMUL, FDIV, FABD */
		return GSI_FP16_PLAIN;
	case 0x04: case 0x14: case 0x15: case 0x1c: case 0x1d:  /* FCMEQ, FCMGE, FACGE, FCMGT, FACGT */
		return GSI_FP16_COMPARE;
	case 0x10: case 0x12: case 0x16: case 0x18: case 0x1e:  /* FMAXNMP, FADDP, FMAXP, FMINNMP, FMINP */
		return GSI_FP16_PAIRWISE;
	case 0x01: case 0x09: case 0x07: case 0x0f:             /* FMLA, FMLS, FRECPS, FRSQRTS */
		return GSI_FP16_FUSED;
	default:
		return 0;
	}
}

/* (of the vector instructions of two registers: how each is done) */
enum { GSI_FP16_ROUNDED = 1, GSI_FP16_UCVT, GSI_FP16_ICVTF, GSI_FP16_CMPZ, GSI_FP16_ABS, GSI_FP16_NEG };

static inline int
gsi_fp16_2misc_kind(uint32_t insn)
{
	const unsigned u = (insn >> 29) & 1, a = (insn >> 23) & 1, op = (insn >> 12) & 31;

	switch (u << 6 | a << 5 | op) {
	case 0x18: case 0x19: case 0x38: case 0x39:             /* FRINTN, FRINTM, FRINTP, FRINTZ */
	case 0x58: case 0x59: case 0x79: case 0x7f:             /* FRINTA, FRINTX, FRINTI, FSQRT */
		return GSI_FP16_ROUNDED;
	case 0x5a: case 0x5b: case 0x5c: case 0x7a: case 0x7b:  /* FCVTNU, FCVTMU, FCVTAU, FCVTPU, FCVTZU */
		return GSI_FP16_UCVT;
	case 0x1d: case 0x5d:                                   /* SCVTF, UCVTF */
		return GSI_FP16_ICVTF;
	case 0x2c: case 0x2d: case 0x2e: case 0x6c: case 0x6d:  /* FCMGT, FCMEQ, FCMLT, FCMGE, FCMLE #0 */
		return GSI_FP16_CMPZ;
	case 0x2f:
		return GSI_FP16_ABS;
	case 0x6f:
		return GSI_FP16_NEG;
	default:
		return 0;
	}
}

static inline int
gsi_fp16_kind(uint32_t insn)
{
	if ((insn & 0x7fe00000u) == 0x1ee00000u) {
		/* (the scalar ones of halves: FP data processing with ftype 11) */
		const bool sf = insn >> 31;
		if ((insn & 0xfc00u) == 0) {
			const unsigned rmode = (insn >> 19) & 3, op = (insn >> 16) & 7;
			if (op <= 1 || ((op == 4 || op == 5) && rmode == 0)) {
				return GSI_FP16_S_CONV;         /* FCVT{N,P,M,Z}{S,U}, FCVTA{S,U} */
			}
			if ((op == 2 || op == 3 || op == 6 || op == 7) && rmode == 0) {
				return GSI_FP16_S_CONV;         /* SCVTF, UCVTF, FMOV to and from */
			}
			return GSI_FP16_NONE;
		}
		if (sf) {
			return GSI_FP16_NONE;
		}
		if ((insn & 0x7c00u) == 0x4000u) {
			const unsigned op = (insn >> 15) & 0x3f;
			return op <= 3 || (op >= 8 && op <= 15 && op != 13) ? GSI_FP16_S_1SRC : GSI_FP16_NONE;
		}
		if ((insn & 0x3c00u) == 0x2000u) {
			return (insn & 0xc000u) == 0 && (insn & 7u) == 0 ? GSI_FP16_S_CMP : GSI_FP16_NONE;
		}
		if ((insn & 0x1c00u) == 0x1000u) {
			return (insn & 0x3e0u) == 0 ? GSI_FP16_S_IMM : GSI_FP16_NONE;
		}
		switch ((insn >> 10) & 3) {
		case 1:
			return GSI_FP16_S_CCMP;
		case 2:
			return ((insn >> 12) & 15) <= 8 ? GSI_FP16_S_2SRC : GSI_FP16_NONE;
		case 3:
			return GSI_FP16_S_CSEL;
		}
		return GSI_FP16_NONE;
	}
	if ((insn & 0xffc00000u) == 0x1fc00000u) {
		return GSI_FP16_S_3SRC;
	}
	if ((insn & 0xdffffc00u) == 0x5e79d800u) {
		return GSI_FP16_S_ICVT;                         /* SCVTF, UCVTF Hd, Hn */
	}
	if ((insn & 0x9f60c400u) == 0x0e400400u) {
		return gsi_fp16_3same_kind(insn) ? GSI_FP16_V_3SAME : GSI_FP16_NONE;
	}
	if ((insn & 0x9fc00400u) == 0x0f000000u) {
		const unsigned op = (insn >> 12) & 15, u = (insn >> 29) & 1;
		return op == 9 || (u == 0 && (op == 1 || op == 5)) ? GSI_FP16_V_ELEM : GSI_FP16_NONE;
	}
	if ((insn & 0x9f7e0c00u & ~(1u << 23)) == 0x0e780800u) {
		return gsi_fp16_2misc_kind(insn) ? GSI_FP16_V_2MISC : GSI_FP16_NONE;
	}
	if ((insn & 0xbff8fc00u) == 0x0f00fc00u) {
		return GSI_FP16_V_IMM;
	}
	return GSI_FP16_NONE;
}

/* --- the trampolines --------------------------------------------------------------------------------------------- */

/* the vector instructions' single-precision (and double: sz) form of three registers, 4S (2D) */
static inline uint32_t
gsi_fp16_3same_wide(uint32_t insn, bool dbl, unsigned d, unsigned n, unsigned m)
{
	uint32_t w = (insn & ~(1u << 22) & ~(3u << 14) & ~(31u << 16) & ~(31u << 5) & ~31u) | 1u << 30 | 1u << 21 |
	    3u << 14;

	return w | (dbl ? 1u << 22 : 0u) | m << 16 | n << 5 | d;
}

/* of two registers, 4S */
static inline uint32_t
gsi_fp16_2misc_wide(uint32_t insn, unsigned d, unsigned n)
{
	return (insn & ~(0x3fu << 17) & ~(31u << 5) & ~31u) | 1u << 30 | 0x10u << 17 | n << 5 | d;
}

static inline unsigned
gsi_fp16_scalar(uint32_t insn, int kind, uint64_t site, uint64_t at, uint32_t *w)
{
	const unsigned d = insn & 31, n = (insn >> 5) & 31, m = (insn >> 16) & 31, a = (insn >> 10) & 31;
	unsigned tmp[4], k = 0, nt = 0;
	/* (the comparisons have no destination: their d is opcode2, or the flags given) */
	uint32_t used = (kind == GSI_FP16_S_CMP || kind == GSI_FP16_S_CCMP ? 0u : 1u << d) | 1u << n;

	if (kind == GSI_FP16_S_IMM) {
		/* the same immediate is the same number in single: FMOV Sd, #imm, then FCVT Hd, Sd (exact) */
		w[k++] = gsi_fp16_as_single(insn);
		w[k++] = gsi_fp16_fcvt_hs(d, d);
		return gsi_lse_back(w, k, site, at);
	}
	if (kind == GSI_FP16_S_CSEL) {
		/* FCSEL Sd, Sn, Sm: the half in its low 16 bits; DUP Hd, Vd.H[0] the rest of it zero */
		w[k++] = gsi_fp16_as_single(insn);
		w[k++] = gsi_fp16_dup_h(d, d);
		return gsi_lse_back(w, k, site, at);
	}
	if (kind == GSI_FP16_S_CONV) {
		const unsigned op = (insn >> 16) & 7;
		if (op == 6) {
			/* FMOV Wd/Xd, Hn: zero-extended */
			w[k++] = gsi_fp16_umov_h(d, n);
			return gsi_lse_back(w, k, site, at);
		}
		if (op == 7) {
			/* FMOV Hd, Wn/Xn: its low 16 bits */
			w[k++] = gsi_fp16_fmov_sw(d, n);
			w[k++] = gsi_fp16_dup_h(d, d);
			return gsi_lse_back(w, k, site, at);
		}
		used = op == 2 || op == 3 ? 1u << d : 1u << n;  /* (the general register's is no vector register) */
	}
	if (kind == GSI_FP16_S_1SRC) {
		const unsigned op = (insn >> 15) & 0x3f;
		if (op == 0) {
			w[k++] = gsi_fp16_dup_h(d, n);                          /* FMOV */
			return gsi_lse_back(w, k, site, at);
		}
		if (op == 1) {
			w[k++] = gsi_fp16_dup_h(d, n);                          /* FABS: the sign cleared */
			w[k++] = gsi_fp16_imm16(false, true, 0xb, d, 0x80);     /* BIC Vd.4H, #0x80, LSL #8 */
			return gsi_lse_back(w, k, site, at);
		}
	}
	if (kind == GSI_FP16_S_2SRC || kind == GSI_FP16_S_CCMP || kind == GSI_FP16_S_3SRC ||
	    (kind == GSI_FP16_S_CMP && !(insn & 8u))) {
		used |= 1u << m;
	}
	if (kind == GSI_FP16_S_3SRC) {
		used |= 1u << a;
	}
	nt = kind == GSI_FP16_S_3SRC ? 4 : 2;
	if (gsi_fp16_temps(nt, used, tmp) != nt) {
		return 0;
	}
	const unsigned A = tmp[0], B = tmp[1], C = tmp[2];
	k = gsi_fp16_save(w, k, tmp, nt);
	switch (kind) {
	case GSI_FP16_S_CONV: {
		const unsigned op = (insn >> 16) & 7;
		if (op == 2 || op == 3) {
			/* SCVTF, UCVTF Hd, Wn/Xn: to double (exact below 2^53; above, a half's infinity, or its largest
			 * rounding toward zero, either way), then to half */
			w[k++] = gsi_fp16_rd(gsi_fp16_as_double(insn), A);
			w[k++] = gsi_fp16_fcvt_hd(d, A);
		} else {
			w[k++] = gsi_fp16_fcvt_dh(A, n);
			w[k++] = gsi_fp16_rn(gsi_fp16_as_double(insn), A);
		}
		break;
	}
	case GSI_FP16_S_1SRC: {
		const unsigned op = (insn >> 15) & 0x3f;
		if (op == 2) {
			/* FNEG: the sign flipped -- EOR with a half of the sign alone, the rest of the register zero */
			w[k++] = gsi_fp16_imm16(false, false, 0xa, A, 0x80);    /* MOVI VA.4H, #0x80, LSL #8 */
			w[k++] = gsi_fp16_dup_h(A, A);
			w[k++] = gsi_fp16_dup_h(d, n);
			w[k++] = gsi_fp16_eor(false, d, d, A);
		} else {
			/* FSQRT, FRINT* */
			w[k++] = gsi_fp16_fcvt_dh(A, n);
			w[k++] = gsi_fp16_rn(gsi_fp16_rd(gsi_fp16_as_double(insn), A), A);
			w[k++] = gsi_fp16_fcvt_hd(d, A);
		}
		break;
	}
	case GSI_FP16_S_CMP:
		w[k++] = gsi_fp16_fcvt_dh(A, n);
		if (insn & 8u) {
			w[k++] = gsi_fp16_rn(gsi_fp16_as_double(insn), A);     /* (against zero) */
		} else {
			w[k++] = gsi_fp16_fcvt_dh(B, m);
			w[k++] = gsi_fp16_rm(gsi_fp16_rn(gsi_fp16_as_double(insn), A), B);
		}
		break;
	case GSI_FP16_S_CCMP:
		w[k++] = gsi_fp16_fcvt_dh(A, n);
		w[k++] = gsi_fp16_fcvt_dh(B, m);
		w[k++] = gsi_fp16_rm(gsi_fp16_rn(gsi_fp16_as_double(insn), A), B);
		break;
	case GSI_FP16_S_2SRC:
		w[k++] = gsi_fp16_fcvt_dh(A, n);
		w[k++] = gsi_fp16_fcvt_dh(B, m);
		if (((insn >> 12) & 15) == 8) {
			/* FNMUL: the product rounded, then its sign flipped (under a directed rounding not the negation
			 * rounded): FMUL, FCVT, and the sign as FNEG's below */
			w[k++] = gsi_fp16_rm(gsi_fp16_rn(gsi_fp16_rd(0x1e600800u, A), A), B);
			w[k++] = gsi_fp16_fcvt_hd(d, A);
			w[k++] = gsi_fp16_imm16(false, false, 0xa, B, 0x80);
			w[k++] = gsi_fp16_dup_h(B, B);
			w[k++] = gsi_fp16_eor(false, d, d, B);
			break;
		}
		w[k++] = gsi_fp16_rm(gsi_fp16_rn(gsi_fp16_rd(gsi_fp16_as_double(insn), A), A), B);
		w[k++] = gsi_fp16_fcvt_hd(d, A);
		break;
	case GSI_FP16_S_3SRC:
		w[k++] = gsi_fp16_fcvt_dh(A, n);
		w[k++] = gsi_fp16_fcvt_dh(B, m);
		w[k++] = gsi_fp16_fcvt_dh(C, a);
		w[k++] = gsi_fp16_ra(gsi_fp16_rm(gsi_fp16_rn(gsi_fp16_rd(gsi_fp16_as_double(insn), A), A), B), C);
		w[k++] = gsi_fp16_fcvt_hd(d, A);
		break;
	case GSI_FP16_S_ICVT: {
		/* SCVTF, UCVTF Hd, Hn of a 16-bit integer: widened to 32 bits, converted exactly to single, rounded to half */
		const bool u = (insn >> 29) & 1;
		w[k++] = gsi_fp16_xtl(u, false, A, n);
		w[k++] = (u ? 0x7e21d800u : 0x5e21d800u) | A << 5 | A;   /* SCVTF/UCVTF SA, SA */
		w[k++] = gsi_fp16_fcvt_hs(d, A);
		break;
	}
	default:
		return 0;
	}
	k = gsi_fp16_restore(w, k, tmp, nt);
	return gsi_lse_back(w, k, site, at);
}

/*
 * A vector one of three registers (or by element: m the element's lanes, made in a register of the trampoline's), in
 * halves of four lanes: the 8H form's two (FCVTL and FCVTL2), the result built in R and moved to d at the end, as n
 * and m may be d.
 */
static inline unsigned
gsi_fp16_vector3(uint32_t insn, int how, bool q, unsigned d, unsigned n, unsigned m, unsigned *tmp, unsigned k,
    uint32_t *w)
{
	const unsigned A = tmp[0], B = tmp[1], R = tmp[2];

	if (how == GSI_FP16_PAIRWISE) {
		/* the pairs of n's lanes, then of m's: of the 4H form, of n:m's four lanes in single at once */
		const uint32_t op = gsi_fp16_3same_wide(insn, false, A, A, B);
		if (!q) {
			w[k++] = gsi_fp16_fcvtl(false, A, n);
			w[k++] = gsi_fp16_fcvtl(false, B, m);
			w[k++] = op;
			w[k++] = gsi_fp16_fcvtn(false, d, A);
			return k;
		}
		for (unsigned h = 0; h < 2; h++) {
			const unsigned src = h ? m : n;
			w[k++] = gsi_fp16_fcvtl(false, A, src);
			w[k++] = gsi_fp16_fcvtl(true, B, src);
			w[k++] = op;
			w[k++] = gsi_fp16_fcvtn(h != 0, R, A);
		}
		w[k++] = gsi_fp16_mov(true, d, R);
		return k;
	}
	if (how == GSI_FP16_FUSED) {
		/* two lanes at a time in double: n, m (and d, FMLA's and FMLS's addend), the fused operation, FCVTXN, FCVTN */
		const unsigned C = tmp[3], A1 = tmp[4], B1 = tmp[5], C1 = tmp[6];
		const bool acc = !((insn >> 11) & 2);           /* (FMLA, FMLS: opcode 001; FRECPS, FRSQRTS: 111) */
		for (unsigned h = 0; h < (q ? 2u : 1u); h++) {
			w[k++] = gsi_fp16_fcvtl(h != 0, A, n);
			w[k++] = gsi_fp16_fcvtl(h != 0, B, m);
			w[k++] = gsi_fp16_fcvtl_d(true, A1, A);
			w[k++] = gsi_fp16_fcvtl_d(false, A, A);
			w[k++] = gsi_fp16_fcvtl_d(true, B1, B);
			w[k++] = gsi_fp16_fcvtl_d(false, B, B);
			if (acc) {
				w[k++] = gsi_fp16_fcvtl(h != 0, C, d);
				w[k++] = gsi_fp16_fcvtl_d(true, C1, C);
				w[k++] = gsi_fp16_fcvtl_d(false, C, C);
				w[k++] = gsi_fp16_3same_wide(insn, true, C, A, B);
				w[k++] = gsi_fp16_3same_wide(insn, true, C1, A1, B1);
			} else {
				w[k++] = gsi_fp16_3same_wide(insn, true, C, A, B);
				w[k++] = gsi_fp16_3same_wide(insn, true, C1, A1, B1);
			}
			w[k++] = gsi_fp16_fcvtxn(false, A, C);
			w[k++] = gsi_fp16_fcvtxn(true, A, C1);
			w[k++] = gsi_fp16_fcvtn(h != 0, R, A);
		}
		w[k++] = gsi_fp16_mov(q, d, R);
		return k;
	}
	/* plain and comparisons: four lanes at a time in single. FABD is FSUB's difference rounded, then its sign cleared
	 * (under a directed rounding not the magnitude rounded) */
	const bool abd = (insn & 0x20803800u) == 0x20801000u;  /* (U1 a1 010) */
	const uint32_t op = abd ? insn & ~(1u << 29) : insn;
	for (unsigned h = 0; h < (q ? 2u : 1u); h++) {
		w[k++] = gsi_fp16_fcvtl(h != 0, A, n);
		w[k++] = gsi_fp16_fcvtl(h != 0, B, m);
		w[k++] = gsi_fp16_3same_wide(op, false, A, A, B);
		w[k++] = how == GSI_FP16_COMPARE ? gsi_fp16_xtn(h != 0, R, A) : gsi_fp16_fcvtn(h != 0, R, A);
	}
	if (abd) {
		w[k++] = gsi_fp16_imm16(true, true, 0xb, R, 0x80);     /* BIC VR.8H, #0x80, LSL #8 */
	}
	w[k++] = gsi_fp16_mov(q, d, R);
	return k;
}

static inline unsigned
gsi_fp16_vector(uint32_t insn, int kind, uint64_t site, uint64_t at, uint32_t *w)
{
	const unsigned d = insn & 31, n = (insn >> 5) & 31;
	const bool q = (insn >> 30) & 1;
	unsigned tmp[8], k = 0;

	if (kind == GSI_FP16_V_IMM) {
		/* FMOV Vd.4H/8H, #imm: the half's bits a:~b:bb:cdefgh:000000, a MOVI of the high byte and an ORR of the low */
		const unsigned imm8 = ((insn >> 16) & 7) << 5 | ((insn >> 5) & 31);
		const unsigned a = imm8 >> 7, b = (imm8 >> 6) & 1, cdefgh = imm8 & 63;
		const unsigned half = a << 15 | (b ^ 1u) << 14 | (b ? 3u : 0u) << 12 | cdefgh << 6;
		w[k++] = gsi_fp16_imm16(q, false, 0xa, d, half >> 8);
		if (half & 0xff) {
			w[k++] = gsi_fp16_imm16(q, false, 0x9, d, half & 0xff);
		}
		return gsi_lse_back(w, k, site, at);
	}
	if (kind == GSI_FP16_V_2MISC) {
		const int how = gsi_fp16_2misc_kind(insn);
		if (how == GSI_FP16_ABS) {
			w[k++] = gsi_fp16_mov(q, d, n);
			w[k++] = gsi_fp16_imm16(q, true, 0xb, d, 0x80); /* BIC Vd.4H/8H, #0x80, LSL #8 */
			return gsi_lse_back(w, k, site, at);
		}
		if (gsi_fp16_temps(2, 1u << d | 1u << n, tmp) != 2) {
			return 0;
		}
		const unsigned A = tmp[0], R = tmp[1];
		k = gsi_fp16_save(w, k, tmp, 2);
		if (how == GSI_FP16_NEG) {
			w[k++] = gsi_fp16_imm16(q, false, 0xa, A, 0x80); /* MOVI VA.4H/8H, #0x80, LSL #8 */
			w[k++] = gsi_fp16_eor(q, d, n, A);
		} else {
			for (unsigned h = 0; h < (q ? 2u : 1u); h++) {
				const bool hi = h != 0;
				if (how == GSI_FP16_ICVTF) {
					/* SCVTF, UCVTF of 16-bit lanes: widened, exact in single, rounded to half */
					w[k++] = gsi_fp16_xtl((insn >> 29) & 1, hi, A, n);
				} else {
					w[k++] = gsi_fp16_fcvtl(hi, A, n);
				}
				w[k++] = gsi_fp16_2misc_wide(insn, A, A);
				/* (FCVT*U: a half is below 65536, an infinity 2^32 - 1, whose low 16 bits are 65535: as the
				 * instruction saturates) */
				w[k++] = how == GSI_FP16_CMPZ || how == GSI_FP16_UCVT ? gsi_fp16_xtn(hi, R, A) :
				    gsi_fp16_fcvtn(hi, R, A);
			}
			w[k++] = gsi_fp16_mov(q, d, R);
		}
		k = gsi_fp16_restore(w, k, tmp, 2);
		return gsi_lse_back(w, k, site, at);
	}
	unsigned m = (insn >> 16) & 31;
	int how;
	uint32_t three = insn;
	if (kind == GSI_FP16_V_ELEM) {
		/* by element: Vm (v0 to v15), lane H:L:M, made the lanes of a register of its own; then as of three */
		m &= 15;
		const unsigned op = (insn >> 12) & 15, u = (insn >> 29) & 1;
		/* (the three registers' form: FMLA U0 a0 001, FMLS U0 a1 001, FMUL U1 a0 011, FMULX U0 a0 011 -- by element,
		 * FMUL is U0 and FMULX U1) */
		three = 0x0e400400u | (q ? 1u << 30 : 0u);
		if (op == 1) {
			three |= 1u << 11;
		} else if (op == 5) {
			three |= 1u << 23 | 1u << 11;
		} else {
			three |= 3u << 11 | (u ? 0u : 1u << 29);
		}
		how = op == 9 ? GSI_FP16_PLAIN : GSI_FP16_FUSED;
	} else {
		how = gsi_fp16_3same_kind(insn);
	}
	const unsigned nt = how == GSI_FP16_FUSED ? 8 : 4;
	if (gsi_fp16_temps(nt, 1u << d | 1u << n | 1u << m, tmp) != nt) {
		return 0;
	}
	k = gsi_fp16_save(w, k, tmp, nt);
	unsigned mm = m;
	if (kind == GSI_FP16_V_ELEM) {
		const unsigned lane = ((insn >> 11) & 1) << 2 | ((insn >> 21) & 1) << 1 | ((insn >> 20) & 1);
		mm = tmp[nt - 1];
		w[k++] = gsi_fp16_dup_lanes(q, mm, m, lane);
	}
	k = gsi_fp16_vector3(three, how, q, d, n, mm, tmp, k, w);
	k = gsi_fp16_restore(w, k, tmp, nt);
	return gsi_lse_back(w, k, site, at);
}

static inline unsigned
gsi_fp16_tramp(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	const int kind = gsi_fp16_kind(insn);

	if (kind == GSI_FP16_NONE) {
		return 0;
	}
	if (kind >= GSI_FP16_V_3SAME) {
		return gsi_fp16_vector(insn, kind, site, at, w);
	}
	return gsi_fp16_scalar(insn, kind, site, at, w);
}

#endif /* GSI_FP16_H */
