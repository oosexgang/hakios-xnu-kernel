/*
 * ARMv8.1's atomic instructions (LSE) and ARMv8.4's release-consistent loads and stores of an offset (LRCPC2) as
 * ARMv8.0's code: a trampoline that a branch in the instruction's place goes to, which does what the instruction does
 * -- with a load- and a store-exclusive, in a loop -- and branches back to the next instruction. For the processors
 * without them (Cortex-A53, A72, A73), where each is otherwise a trap that the stub answers (gsi/stub/a64v80.h),
 * a few microseconds a time: the shared cache has about a million, every retain and release, every lock. And ARMv8.3's
 * FJCVTZS, JavaScript's double to int32, likewise, with integers (gsi_lse_jscvt(), below). ARMv8.2's half-precision
 * arithmetic in single and double (gsi_fp16.h). And the reads of the timer the kernel has made traps (gsi_user.h's
 * GSI_UDF_COUNTER: the kernel's time is 24 MHz over any host's counter), done in place with the scale
 * (gsi_lse_counter(), below).
 *
 * The registers a trampoline works with it keeps below the stack's red zone (Darwin's 128 bytes, which a function
 * may use without moving sp) and gives back, NZCV too where it compares: the code around sees only what the
 * instruction does. A signal on the way finds sp below what the trampoline keeps. Between the load- and the
 * store-exclusive there is no other access to memory, as the architecture asks for the loop's progress. Acquire and
 * release are the instruction's: LDAXR for its acquire, STLXR for its release. A compare-and-swap that fails stores
 * nothing, and clears the exclusive monitor -- but CASP's: a pair is read whole (single-copy atomic) only by a
 * load-exclusive pair whose store-exclusive then succeeds, so the pair that differs is stored back as it was read, as
 * the compiler's own CASP of ARMv8.0 does (__aarch64_cas16).
 *
 * gsi_lse_tramp(insn, site, at, out): the trampoline, at the address `at`, of insn at `site` (the addresses the
 * code runs at): its words in out[GSI_LSE_WORDS], their number; 0 if insn is not one it does (the forms the
 * architecture leaves unpredictable or unallocated), or the branch back cannot reach.
 * gsi_lse_inplace(insn): an instruction of the same size that does what insn does (LDAPR: LDAR, which orders more),
 * 0 if there is none.
 * Both freestanding: the kernel's (gsi_lse.c) and workbench/gsi_lse_test.c's.
 */
#ifndef GSI_LSE_H
#define GSI_LSE_H

#include <stdint.h>
#include <stdbool.h>

#define GSI_LSE_WORDS   64              /* a trampoline's words at most (FJCVTZS's: 56; a half-precision FMLA's: 39) */
#define GSI_LSE_RED     128             /* Darwin's red zone below sp */

/* (the instruction's kind) */
enum { GSI_LSE_NONE, GSI_LSE_ATOMIC, GSI_LSE_RCPC, GSI_LSE_RCPC2, GSI_LSE_JSCVT, GSI_LSE_FP16, GSI_LSE_COUNTER, GSI_LSE_SVC };

/* (gsi_user.h's GSI_UDF_COUNTER: udf #(0xC000 | kind << 5 | t), a read of the timer -- VCT 0, PCT 1, FRQ 2 -- into Xt) */
#define GSI_LSE_UDF_COUNTER     0x0000c000u
#define GSI_LSE_UDF_COUNTER_MASK 0xfffff000u

/*
 * The kernel's time, as the stub's answer to such a trap has it: floor(counter * num / den) of CNTVCT_EL0, freq for
 * CNTFRQ_EL0. Set before the first page is done; freq 0: the reads stay traps.
 */
static struct {
	uint64_t        num, den, freq;
} gsi_lse_time;

static inline int gsi_fp16_kind(uint32_t insn);

/* which of them insn is: LSE's CAS, CASP, LD<op>, ST<op> and SWP; LDAPR; LDAPUR, LDAPURS* and STLUR; FJCVTZS; a
 * half-precision one; the kernel's trap of a read of the timer; a system call (svc #0x80) */
static inline int
gsi_lse_kind(uint32_t insn)
{
	if (insn == 0xd4001001u) {
		return GSI_LSE_SVC;
	}
	if ((insn & GSI_LSE_UDF_COUNTER_MASK) == GSI_LSE_UDF_COUNTER) {
		return ((insn >> 5) & 0x7f) <= 2 ? GSI_LSE_COUNTER : GSI_LSE_NONE;
	}
	if ((insn & 0xfffffc00u) == 0x1e7e0000u) {
		return GSI_LSE_JSCVT;                           /* FJCVTZS Wd, Dn */
	}
	if ((insn & 0x3fa07c00) == 0x08a07c00 || (insn & 0xbfa07c00) == 0x08207c00) {
		return GSI_LSE_ATOMIC;                          /* CAS, CASP */
	}
	if ((insn & 0x3f200c00) == 0x38200000) {
		const unsigned o3 = (insn >> 15) & 1, opc = (insn >> 12) & 7;
		if (o3 == 0 || opc == 0) {
			return GSI_LSE_ATOMIC;                  /* LD<op> (ST<op>), SWP */
		}
		if (opc == 4 && ((insn >> 16) & 31) == 31 && ((insn >> 22) & 3) == 2) {
			return GSI_LSE_RCPC;                    /* LDAPR */
		}
		return GSI_LSE_NONE;
	}
	if ((insn & 0x3f200c00) == 0x19000000) {
		return GSI_LSE_RCPC2;                           /* LDAPUR, LDAPURS*, STLUR */
	}
	return gsi_fp16_kind(insn) ? GSI_LSE_FP16 : GSI_LSE_NONE;
}

/* B from `from` to `to`, 0 if out of its reach (128 MB either way) */
static inline uint32_t
gsi_lse_b(uint64_t from, uint64_t to)
{
	const int64_t d = (int64_t)(to - from);

	if (d < -(1LL << 27) || d >= (1LL << 27)) {
		return 0;
	}
	return 0x14000000u | (uint32_t)(((uint64_t)d >> 2) & 0x3ffffffu);
}

static inline uint32_t
gsi_lse_inplace(uint32_t insn)
{
	if (gsi_lse_kind(insn) == GSI_LSE_RCPC) {
		return (insn & 0xc00003ffu) | 0x08dffc00u;      /* LDAR of the size, the same registers */
	}
	return 0;
}

/* --- the instructions a trampoline is made of -------------------------------------------------------------------- */

#define GSI_LSE_SF(x)           ((x) ? 1u << 31 : 0u)   /* (an ALU instruction's 64-bit form) */

static inline uint32_t gsi_lse_ldxr(unsigned size, bool acq, unsigned n, unsigned t)
{ return 0x085f7c00u | (size << 30) | (acq ? 1u << 15 : 0) | (n << 5) | t; }
static inline uint32_t gsi_lse_stxr(unsigned size, bool rel, unsigned s, unsigned n, unsigned t)
{ return 0x08007c00u | (size << 30) | (s << 16) | (rel ? 1u << 15 : 0) | (n << 5) | t; }
/* LDXP, LDAXP; STXP, STLXP (sz: 0 a pair of w, 1 of x) */
static inline uint32_t gsi_lse_ldxp(unsigned sz, bool acq, unsigned n, unsigned t, unsigned t2)
{ return 0x887f0000u | (sz << 30) | (acq ? 1u << 15 : 0) | (t2 << 10) | (n << 5) | t; }
static inline uint32_t gsi_lse_stxp(unsigned sz, bool rel, unsigned s, unsigned n, unsigned t, unsigned t2)
{ return 0x88200000u | (sz << 30) | (s << 16) | (rel ? 1u << 15 : 0) | (t2 << 10) | (n << 5) | t; }
static inline uint32_t gsi_lse_ldar(unsigned size, unsigned n, unsigned t)
{ return 0x08dffc00u | (size << 30) | (n << 5) | t; }
static inline uint32_t gsi_lse_stlr(unsigned size, unsigned n, unsigned t)
{ return 0x089ffc00u | (size << 30) | (n << 5) | t; }
/* ADD, BIC, EOR, ORR (shifted register, no shift): d = n op m */
#define GSI_LSE_ADD             0x0b000000u
#define GSI_LSE_BIC             0x0a200000u
#define GSI_LSE_EOR             0x4a000000u
#define GSI_LSE_ORR             0x2a000000u
static inline uint32_t gsi_lse_alu(uint32_t op, bool x, unsigned d, unsigned n, unsigned m)
{ return op | GSI_LSE_SF(x) | (m << 16) | (n << 5) | d; }
static inline uint32_t gsi_lse_mov(bool x, unsigned d, unsigned m)
{ return gsi_lse_alu(GSI_LSE_ORR, x, d, 31, m); }
static inline uint32_t gsi_lse_cmp(bool x, unsigned n, unsigned m)
{ return 0x6b00001fu | GSI_LSE_SF(x) | (m << 16) | (n << 5); }
static inline uint32_t gsi_lse_csel(bool x, unsigned d, unsigned n, unsigned m, unsigned cond)
{ return 0x1a800000u | GSI_LSE_SF(x) | (m << 16) | (cond << 12) | (n << 5) | d; }
/* SXTB, SXTH (to 32 bits, or 64), SXTW: SBFM d, n, #0, #(bits - 1) */
static inline uint32_t gsi_lse_sxt(bool x, unsigned bits, unsigned d, unsigned n)
{ return (x ? 0x93400000u : 0x13000000u) | ((bits - 1) << 10) | (n << 5) | d; }
/* AND d, n, #(2^bits - 1) (W) */
static inline uint32_t gsi_lse_uxt(unsigned bits, unsigned d, unsigned n)
{ return 0x12000000u | ((bits - 1) << 10) | (n << 5) | d; }
/* ADD or SUB d, n, #v (64 bits; n 31 is sp) */
static inline uint32_t gsi_lse_addi(unsigned d, unsigned n, int64_t v)
{ return (v < 0 ? 0xd1000000u : 0x91000000u) | ((uint32_t)(v < 0 ? -v : v) << 10) | (n << 5) | d; }
static inline uint32_t gsi_lse_cbnz(bool x, unsigned t, int words)
{ return 0x35000000u | GSI_LSE_SF(x) | (((uint32_t)words & 0x7ffffu) << 5) | t; }
/* STP and LDP of x registers: pre-index (sp moved down first), offset, post-index (sp moved up after) */
static inline uint32_t gsi_lse_stp_pre(unsigned a, unsigned b, int off)
{ return 0xa9800000u | (((uint32_t)(off / 8) & 0x7f) << 15) | (b << 10) | (31u << 5) | a; }
static inline uint32_t gsi_lse_stp(unsigned a, unsigned b, int off)
{ return 0xa9000000u | (((uint32_t)(off / 8) & 0x7f) << 15) | (b << 10) | (31u << 5) | a; }
static inline uint32_t gsi_lse_ldp(unsigned a, unsigned b, int off)
{ return 0xa9400000u | (((uint32_t)(off / 8) & 0x7f) << 15) | (b << 10) | (31u << 5) | a; }
static inline uint32_t gsi_lse_ldp_post(unsigned a, unsigned b, int off)
{ return 0xa8c00000u | (((uint32_t)(off / 8) & 0x7f) << 15) | (b << 10) | (31u << 5) | a; }
static inline uint32_t gsi_lse_str(unsigned t, int off)
{ return 0xf9000000u | ((uint32_t)(off / 8) << 10) | (31u << 5) | t; }
static inline uint32_t gsi_lse_ldr(unsigned t, int off)
{ return 0xf9400000u | ((uint32_t)(off / 8) << 10) | (31u << 5) | t; }
#define GSI_LSE_MRS_NZCV        0xd53b4200u     /* | t */
#define GSI_LSE_MSR_NZCV        0xd51b4200u     /* | t */
#define GSI_LSE_MRS_FPCR        0xd53b4400u     /* | t */
#define GSI_LSE_MRS_FPSR        0xd53b4420u     /* | t */
#define GSI_LSE_MSR_FPSR        0xd51b4420u     /* | t */
#define GSI_LSE_CLREX           0xd5033f5fu

/* conditions */
#define GSI_LSE_HI              0x8
#define GSI_LSE_LO              0x3
#define GSI_LSE_GT              0xc
#define GSI_LSE_LT              0xb
#define GSI_LSE_EQ              0x0
#define GSI_LSE_NE              0x1
#define GSI_LSE_GE              0xa

/* --- the trampolines --------------------------------------------------------------------------------------------- */

/* the registers a trampoline may take: none of those in `used`, the instruction's (sp, xzr: 31, never among them) */
static inline unsigned
gsi_lse_temps_of(unsigned want, uint32_t used, unsigned *tmp)
{
	static const uint8_t pool[] = { 16, 17, 9, 10, 11, 12, 13, 14, 15 };
	unsigned got = 0;

	for (unsigned i = 0; i < sizeof(pool) && got < want; i++) {
		if (!(used & (1u << pool[i]))) {
			tmp[got++] = pool[i];
		}
	}
	return got;
}

static inline unsigned
gsi_lse_temps(unsigned want, unsigned s, unsigned n, unsigned t, unsigned *tmp)
{
	return gsi_lse_temps_of(want, 1u << s | 1u << n | 1u << t, tmp);
}

/* the frame below the red zone that keeps nt registers, and their saving and giving back */
static inline unsigned
gsi_lse_frame(unsigned nt)
{
	return GSI_LSE_RED + 16 * ((nt + 1) / 2);
}

static inline unsigned
gsi_lse_save(uint32_t *w, unsigned k, const unsigned *tmp, unsigned nt)
{
	const int frame = (int)gsi_lse_frame(nt);

	w[k++] = gsi_lse_stp_pre(tmp[0], tmp[1], -frame);
	for (unsigned i = 2; i < nt; i += 2) {
		w[k++] = i + 1 < nt ? gsi_lse_stp(tmp[i], tmp[i + 1], 8 * (int)i) : gsi_lse_str(tmp[i], 8 * (int)i);
	}
	return k;
}

static inline unsigned
gsi_lse_restore(uint32_t *w, unsigned k, const unsigned *tmp, unsigned nt)
{
	const int frame = (int)gsi_lse_frame(nt);

	for (unsigned i = 2; i < nt; i += 2) {
		w[k++] = i + 1 < nt ? gsi_lse_ldp(tmp[i], tmp[i + 1], 8 * (int)i) : gsi_lse_ldr(tmp[i], 8 * (int)i);
	}
	w[k++] = gsi_lse_ldp_post(tmp[0], tmp[1], frame);
	return k;
}

/* the last word: the branch back to the instruction after the site; 0 if out of reach */
static inline unsigned
gsi_lse_back(uint32_t *w, unsigned k, uint64_t site, uint64_t at)
{
	const uint32_t b = gsi_lse_b(at + 4 * k, site + 4);

	if (b == 0) {
		return 0;
	}
	w[k++] = b;
	return k;
}

/* LDAPUR, LDAPURS*, STLUR: the address made in a register, then LDAR or STLR there */
static inline unsigned
gsi_lse_rcpc2(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	const unsigned size = insn >> 30, opc = (insn >> 22) & 3, n = (insn >> 5) & 31, t = insn & 31;
	const int64_t imm = (int64_t)((uint64_t)((insn >> 12) & 0x1ff) << 55) >> 55;
	unsigned k = 0;

	if ((opc == 2 && size == 3) || (opc == 3 && size >= 2)) {
		return 0;                                       /* (unallocated) */
	}
	if (opc != 0) {
		/* a load: the address in its own destination, which it then overwrites (xzr's: none to load into) */
		if (t == 31) {
			return 0;
		}
		w[k++] = gsi_lse_addi(t, n, imm);
		w[k++] = gsi_lse_ldar(size, t, t);
		if (opc == 2) {
			w[k++] = gsi_lse_sxt(true, 8u << size, t, t);  /* to 64 bits (LDAPURSB, SH, SW to x) */
		} else if (opc == 3) {
			w[k++] = gsi_lse_sxt(false, 8u << size, t, t); /* to 32 */
		}
		return gsi_lse_back(w, k, site, at);
	}
	/* a store: the address in a register of its own, kept below the red zone (sp's offset past that frame) */
	unsigned a;
	unsigned tmp[2];
	if (gsi_lse_temps(2, 31, n, t, tmp) != 2) {
		return 0;
	}
	a = tmp[0];
	const int frame = (int)gsi_lse_frame(2);
	w[k++] = gsi_lse_stp_pre(tmp[0], tmp[1], -frame);
	w[k++] = gsi_lse_addi(a, n, n == 31 ? imm + frame : imm);
	w[k++] = gsi_lse_stlr(size, a, t);
	w[k++] = gsi_lse_ldp_post(tmp[0], tmp[1], frame);
	return gsi_lse_back(w, k, site, at);
}

/*
 * CASP: the pair compared half by half; equal, the new pair stored; not, the pair read stored back (which makes the
 * read of it whole); either way the pair read into Rs, Rs+1 (Rs+1 xzr when Rs is x30: compared with zero, not written)
 */
static inline unsigned
gsi_lse_casp(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	const unsigned sz = (insn >> 30) & 1, s = (insn >> 16) & 31, n = (insn >> 5) & 31, t = insn & 31;
	const bool acq = (insn >> 22) & 1, rel = (insn >> 15) & 1, x = sz;
	unsigned tmp[4], k = 0;

	if ((s & 1) || (t & 1)) {
		return 0;                                       /* (an odd register: unallocated) */
	}
	/* the registers: the pair read, the status (the comparisons' first), the base for sp's */
	const unsigned want = 3 + (n == 31);
	if (gsi_lse_temps_of(want, 1u << s | 1u << (s + 1) | 1u << t | 1u << (t + 1) | 1u << n, tmp) != want) {
		return 0;
	}
	const unsigned old0 = tmp[0], old1 = tmp[1], st = tmp[2], base = n == 31 ? tmp[3] : n;

	k = gsi_lse_save(w, k, tmp, want);
	if (n == 31) {
		w[k++] = gsi_lse_addi(base, 31, gsi_lse_frame(want));
	}
	const unsigned loop = k;
	w[k++] = gsi_lse_ldxp(sz, acq, base, old0, old1);
	w[k++] = gsi_lse_alu(GSI_LSE_EOR, x, st, old0, s);
	const unsigned differ0 = k++;                           /* (cbnz st, differ: below) */
	w[k++] = gsi_lse_alu(GSI_LSE_EOR, x, st, old1, s + 1);
	const unsigned differ1 = k++;
	w[k++] = gsi_lse_stxp(sz, rel, st, base, t, t + 1);
	w[k] = gsi_lse_cbnz(false, st, (int)loop - (int)k);
	k++;
	w[k++] = 0x14000003u;                                   /* b over the store back */
	w[differ0] = gsi_lse_cbnz(x, st, (int)k - (int)differ0);
	w[differ1] = gsi_lse_cbnz(x, st, (int)k - (int)differ1);
	w[k++] = gsi_lse_stxp(sz, false, st, base, old0, old1);
	w[k] = gsi_lse_cbnz(false, st, (int)loop - (int)k);
	k++;
	w[k++] = gsi_lse_mov(x, s, old0);
	if (s + 1 != 31) {
		w[k++] = gsi_lse_mov(x, s + 1, old1);
	}
	k = gsi_lse_restore(w, k, tmp, want);
	return gsi_lse_back(w, k, site, at);
}

/*
 * FJCVTZS Wd, Dn (ARMv8.3's JSCVT, which no Snapdragon core before the Cortex-A710 has: JavaScriptCore's and WebCore's
 * every double made a JavaScript number, about 1100 of them) with the integers of ARMv8.0: FPToFixedJS of the
 * architecture, the double taken apart -- NaN and infinity 0 and IOC; outside int32 the low 32 bits of the integer
 * and IOC; a fraction cut off, IXC; a denormal 0, IDC where FPCR.FZ flushes it (else IXC); NZCV 0Z00, Z where the
 * number is an int32's exactly (not -0). FPSR's flags are or-ed in as the instruction's own; Wd zero-extended (WZR:
 * only NZCV). Four registers of its own, kept below the red zone; no other register of the code around touched.
 */
static inline unsigned
gsi_lse_jscvt(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	const unsigned d = insn & 31, n = (insn >> 5) & 31;
	unsigned tmp[4], k = 0;

	if (gsi_lse_temps_of(4, d == 31 ? 0 : 1u << d, tmp) != 4) {
		return 0;
	}
	const unsigned a = tmp[0], e = tmp[1], m = tmp[2], t = tmp[3];
	/* (the branches forward, patched once their targets are known: the word, its kind, its label) */
	enum { L_SMALL, L_INVALID, L_BIG, L_OVER, L_INEXACT, L_ZERO, L_FLAG, L_DONE, L_N };
	unsigned at_[L_N], fix[16], fixl[16], nfix = 0;
#define GSI_JS_FIX(label, word) do { fix[nfix] = k; fixl[nfix++] = (label); w[k++] = (word); } while (0)

	k = gsi_lse_save(w, k, tmp, 4);
	w[k++] = 0x9e660000u | (n << 5) | a;                    /* fmov a, Dn: the bits */
	w[k++] = 0xd3400000u | (52u << 16) | (62u << 10) | (a << 5) | e;   /* ubfx e, a, #52, #11: the exponent */
	w[k++] = 0xf100001fu | (1023u << 10) | (e << 5);        /* cmp e, #1023 */
	GSI_JS_FIX(L_SMALL, 0x54000000u | GSI_LSE_LO);          /* b.lo small: |x| < 1 */
	w[k++] = 0xf100001fu | (2047u << 10) | (e << 5);        /* cmp e, #2047 */
	GSI_JS_FIX(L_INVALID, 0x54000000u | GSI_LSE_EQ);        /* b.eq invalid: NaN, infinity */
	w[k++] = 0x92400000u | (51u << 10) | (a << 5) | m;      /* and m, a, #(2^52 - 1) */
	w[k++] = 0xb2400000u | (12u << 16) | (m << 5) | m;      /* orr m, m, #2^52: the significand */
	w[k++] = 0xf1000000u | (1075u << 10) | (e << 5) | e;    /* subs e, e, #1075: its shift left */
	GSI_JS_FIX(L_BIG, 0x54000000u | GSI_LSE_GE);            /* b.ge big: at least 2^52 */
	w[k++] = 0xcb0003e0u | (e << 16) | e;                   /* neg e, e: the shift right, 1 to 52 */
	w[k++] = 0xcb0003e0u | (e << 16) | t;                   /* neg t, e: 64 less it (mod 64) */
	w[k++] = 0x9ac02000u | (t << 16) | (m << 5) | t;        /* lsl t, m, t: the fraction's bits, at the top */
	w[k++] = 0x9ac02400u | (e << 16) | (m << 5) | m;        /* lsr m, m, e: the integer part */
	w[k++] = 0xf100001fu | (a << 5);                        /* cmp a, #0 */
	w[k++] = 0xda800400u | (m << 16) | (GSI_LSE_GE << 12) | (m << 5) | m;  /* cneg m, m, lt */
	w[k++] = 0x93407c00u | (m << 5) | e;                    /* sxtw e, wm */
	w[k++] = gsi_lse_cmp(true, e, m);                       /* an int32's? */
	GSI_JS_FIX(L_OVER, 0x54000000u | GSI_LSE_NE);           /* b.ne over */
	GSI_JS_FIX(L_INEXACT, 0xb5000000u | t);                 /* cbnz t, inexact */
	w[k++] = 0xd2a80000u | e;                               /* mov e, #0x40000000: Z */
	GSI_JS_FIX(L_DONE, 0x14000000u);                        /* b done */
	at_[L_SMALL] = k;
	w[k++] = gsi_lse_mov(true, m, 31);                      /* mov m, xzr: 0 */
	w[k++] = 0xd37ff800u | (a << 5) | t;                    /* lsl t, a, #1: the magnitude */
	GSI_JS_FIX(L_ZERO, 0xb4000000u | t);                    /* cbz t, zero */
	GSI_JS_FIX(L_INEXACT, 0xb5000000u | e);                 /* cbnz e, inexact: a normal number's fraction */
	w[k++] = GSI_LSE_MRS_FPCR | t;                          /* a denormal: flushed (FZ), or a fraction */
	GSI_JS_FIX(L_INEXACT, 0x36000000u | (24u << 19) | t);   /* tbz t, #24, inexact */
	w[k++] = 0xd2800000u | (0x80u << 5) | t;                /* mov t, #IDC */
	GSI_JS_FIX(L_FLAG, 0x14000000u);                        /* b flag */
	at_[L_ZERO] = k;
	w[k++] = 0xd2a80000u | e;                               /* mov e, #0x40000000 */
	w[k++] = 0xf100001fu | (a << 5);                        /* cmp a, #0: +0's bits */
	w[k++] = gsi_lse_csel(true, e, e, 31, GSI_LSE_EQ);      /* Z for +0 alone */
	GSI_JS_FIX(L_DONE, 0x14000000u);                        /* b done */
	at_[L_BIG] = k;
	w[k++] = 0x9ac02000u | (e << 16) | (m << 5) | m;        /* lsl m, m, e (e mod 64) */
	w[k++] = 0xf100001fu | (32u << 10) | (e << 5);          /* cmp e, #32 */
	w[k++] = gsi_lse_csel(true, m, m, 31, GSI_LSE_LO);      /* the low 32 bits: none from 2^84 */
	w[k++] = 0xf100001fu | (a << 5);                        /* cmp a, #0 */
	w[k++] = 0xda800400u | (m << 16) | (GSI_LSE_GE << 12) | (m << 5) | m;  /* cneg m, m, lt */
	GSI_JS_FIX(L_OVER, 0x14000000u);                        /* b over */
	at_[L_INVALID] = k;
	w[k++] = gsi_lse_mov(true, m, 31);                      /* mov m, xzr */
	at_[L_OVER] = k;
	w[k++] = 0xd2800000u | (0x1u << 5) | t;                 /* mov t, #IOC */
	GSI_JS_FIX(L_FLAG, 0x14000000u);                        /* b flag */
	at_[L_INEXACT] = k;
	w[k++] = 0xd2800000u | (0x10u << 5) | t;                /* mov t, #IXC */
	at_[L_FLAG] = k;
	w[k++] = GSI_LSE_MRS_FPSR | e;
	w[k++] = gsi_lse_alu(GSI_LSE_ORR, true, e, e, t);
	w[k++] = GSI_LSE_MSR_FPSR | e;
	w[k++] = gsi_lse_mov(true, e, 31);                      /* mov e, xzr: no Z */
	at_[L_DONE] = k;
	w[k++] = GSI_LSE_MSR_NZCV | e;
	if (d != 31) {
		w[k++] = gsi_lse_mov(false, d, m);              /* mov wd, wm */
	}
	k = gsi_lse_restore(w, k, tmp, 4);
	for (unsigned i = 0; i < nfix; i++) {
		const uint32_t word = w[fix[i]], off = at_[fixl[i]] - fix[i];
		if ((word & 0x7c000000u) == 0x14000000u) {
			w[fix[i]] = word | (off & 0x3ffffffu);  /* b */
		} else if ((word & 0x7e000000u) == 0x36000000u) {
			w[fix[i]] = word | ((off & 0x3fffu) << 5);      /* tbz */
		} else {
			w[fix[i]] = word | ((off & 0x7ffffu) << 5);     /* b.cond, cbz, cbnz */
		}
	}
#undef GSI_JS_FIX
	return gsi_lse_back(w, k, site, at);
}

/* MOVZ, then MOVK of each 16 bits more: v into Xd */
static inline unsigned
gsi_lse_movx(uint32_t *w, unsigned k, unsigned d, uint64_t v)
{
	w[k++] = 0xd2800000u | (uint32_t)(v & 0xffff) << 5 | d;
	for (unsigned s = 1; s < 4 && (v >> (16 * s)) != 0; s++) {
		w[k++] = 0xf2800000u | s << 21 | (uint32_t)((v >> (16 * s)) & 0xffff) << 5 | d;
	}
	return k;
}

/*
 * The timer's read the kernel made udf #(0xC000 | kind << 5 | t): CNTVCT_EL0 (Linux lets a process read that one, for
 * both) scaled as the stub would -- (counter / den) * num + (counter % den) * num / den, exact below 2^64 for num and
 * den below 2^32 -- or CNTFRQ's frequency. A call of mach_absolute_time() is one: audiomxd's loop of them was half its
 * time in the stub's signal. Three registers of its own; NZCV untouched.
 */
static inline unsigned
gsi_lse_counter(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	const unsigned kind = (insn >> 5) & 0x7f, t = insn & 31;
	const uint64_t num = gsi_lse_time.num, den = gsi_lse_time.den;
	unsigned tmp[3], k = 0;

	if (gsi_lse_time.freq == 0 || num >= (1ull << 32) || den >= (1ull << 32)) {
		return 0;
	}
	if (t == 31) {
		return gsi_lse_back(w, k, site, at);            /* (into xzr: nothing) */
	}
	if (kind == 2) {
		k = gsi_lse_movx(w, k, t, gsi_lse_time.freq);
		return gsi_lse_back(w, k, site, at);
	}
	w[k++] = 0xd53be040u | t;                               /* mrs xt, CNTVCT_EL0 */
	if (num == 0 || den == 0 || num == den) {
		return gsi_lse_back(w, k, site, at);
	}
	if (gsi_lse_temps_of(3, 1u << t, tmp) != 3) {
		return 0;
	}
	const unsigned a = tmp[0], q = tmp[1], r = tmp[2];
	k = 0;
	k = gsi_lse_save(w, k, tmp, 3);
	w[k++] = 0xd53be040u | t;                               /* mrs xt, CNTVCT_EL0 */
	k = gsi_lse_movx(w, k, a, den);
	w[k++] = 0x9ac00800u | a << 16 | t << 5 | q;            /* udiv q, t, a */
	w[k++] = 0x9b008000u | a << 16 | t << 10 | q << 5 | r;  /* msub r, q, a, t: the remainder */
	k = gsi_lse_movx(w, k, a, num);
	w[k++] = 0x9b007c00u | a << 16 | q << 5 | q;            /* mul q, q, a */
	w[k++] = 0x9b007c00u | a << 16 | r << 5 | r;            /* mul r, r, a */
	k = gsi_lse_movx(w, k, a, den);
	w[k++] = 0x9ac00800u | a << 16 | r << 5 | r;            /* udiv r, r, a */
	w[k++] = 0x8b000000u | r << 16 | q << 5 | t;            /* add t, q, r */
	k = gsi_lse_restore(w, k, tmp, 3);
	return gsi_lse_back(w, k, site, at);
}

#include "gsi_fp16.h"

/*
 * The Cortex-A53's errata 843419 and 835769, in every one of its revisions and in Qualcomm's Kryo 2xx Silver, which is
 * one: code the toolchains of Android and Linux make so as not to meet them (lld's --fix-cortex-a53-843419, clang's and
 * GCC's -mfix-cortex-a53-835769) and Apple's, for processors without them, does not.
 *
 * 843419: an ADRP at an address whose low 12 bits are 0xff8 or 0xffc; then a load or store that does not load its
 * register; then, at once or after one instruction that is not a branch, a load or store of an unsigned immediate
 * offset from the ADRP's register -- which may use a wrong address. The ADRP is the one taken away: a branch in its
 * place to a trampoline of the same ADRP (its immediate made from the trampoline's page) and a branch back, which
 * breaks the sequence. 835769: a 64-bit multiply-accumulate (MADD, MSUB, SMADDL, SMSUBL, UMADDL, UMSUBL; its addend
 * not xzr: no multiplication alone) right after a load, store or prefetch -- which may give a wrong result. The
 * multiply-accumulate is the one moved, to a trampoline of it and a branch back: the branch in its place comes
 * between it and the access, as the compilers' NOP does.
 *
 * gsi_lse_a53_site(w, i, n, va): whether word i of the n of a page (its address va) is one of them -- an ADRP of
 * 843419's (one at the page's end, its sequence going on in the next page, which a page's fill cannot see, taken as
 * one) or 835769's multiply-accumulate (the page's first word, its access in the previous page, likewise).
 * gsi_lse_moved(insn, site, at, out): the trampoline of such an ADRP or multiply-accumulate, 0 for another instruction.
 */
static inline bool
gsi_lse_is_mem(uint32_t insn)
{
	return (insn & 0x0a000000u) == 0x08000000u;             /* (the loads and stores, any) */
}

static inline bool
gsi_lse_is_adrp(uint32_t insn)
{
	return (insn & 0x9f000000u) == 0x90000000u;
}

static inline bool
gsi_lse_is_mac64(uint32_t insn)
{
	const uint32_t op = insn & 0xffe08000u;

	return (op == 0x9b000000u || op == 0x9b008000u || op == 0x9b200000u || op == 0x9b208000u ||
	       op == 0x9ba00000u || op == 0x9ba08000u) && ((insn >> 10) & 31) != 31;
}

/* (843419's last instruction: a load or store of an unsigned immediate offset from base) */
static inline bool
gsi_lse_is_uimm_from(uint32_t insn, unsigned base)
{
	return (insn & 0x3b000000u) == 0x39000000u && ((insn >> 5) & 31) == base;
}

static inline bool
gsi_lse_is_branch(uint32_t insn)
{
	return (insn & 0x7c000000u) == 0x14000000u || (insn & 0xfe000000u) == 0x54000000u ||
	       (insn & 0x7c000000u) == 0x34000000u || (insn & 0xfe000000u) == 0xd6000000u;
}

static inline bool
gsi_lse_a53_site(const uint32_t *w, unsigned i, unsigned n, uint64_t va)
{
	const uint32_t insn = w[i];

	if (gsi_lse_is_mac64(insn)) {
		return i == 0 || gsi_lse_is_mem(w[i - 1]);
	}
	if (!gsi_lse_is_adrp(insn) || ((va & 0xfff) != 0xff8 && (va & 0xfff) != 0xffc)) {
		return false;
	}
	const unsigned rn = insn & 31;
	if (i + 1 >= n) {
		return true;
	}
	const uint32_t i2 = w[i + 1];
	/* (a load into the ADRP's register: what follows is not from the ADRP's address) */
	if (!gsi_lse_is_mem(i2) || ((i2 & (1u << 22)) && (i2 & 31) == rn && (i2 & 0x3b000000u) == 0x39000000u)) {
		return false;
	}
	if (i + 2 >= n) {
		return true;
	}
	const uint32_t i3 = w[i + 2];
	if (gsi_lse_is_uimm_from(i3, rn)) {
		return true;
	}
	if (gsi_lse_is_branch(i3)) {
		return false;
	}
	return i + 3 >= n || gsi_lse_is_uimm_from(w[i + 3], rn);
}

static inline unsigned
gsi_lse_moved(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	unsigned k = 0;

	if (gsi_lse_is_adrp(insn)) {
		/* the page it names, from the trampoline's (within 4 GB: the holes are within 128 MB) */
		const int64_t imm = (int64_t)((uint64_t)((((insn >> 5) & 0x7ffffu) << 2) | ((insn >> 29) & 3)) << 43) >> 43;
		const uint64_t page = (site & ~0xfffull) + (uint64_t)(imm * 4096);
		const int64_t d = (int64_t)(page - (at & ~0xfffull)) / 4096;
		if (d < -(1LL << 20) || d >= (1LL << 20)) {
			return 0;
		}
		const uint32_t u = (uint32_t)d & 0x1fffffu;
		w[k++] = 0x90000000u | ((u & 3) << 29) | ((u >> 2) << 5) | (insn & 31);
	} else if (gsi_lse_is_mac64(insn)) {
		w[k++] = insn;
	} else {
		return 0;
	}
	return gsi_lse_back(w, k, site, at);
}

/*
 * svc #0x80: a system call without a signal (gsi_user.h's GSI_SVC_*), to the stub's way in at entry -- its words
 * where gsi_user.h says, the way back at word 5 (GSI_SVC_TAIL), the svc as it was at 8 (GSI_SVC_FALLBACK), site+4 at
 * word 14 (GSI_SVC_SITE). Not gsi_lse_tramp()'s: the entry is the stub's, which the kernel learns from it.
 */
#define GSI_LSE_SVC_WORDS       16
static inline unsigned
gsi_lse_svc(uint64_t site, uint64_t at, uint64_t entry, uint32_t *w)
{
	unsigned k = 0;

	if (entry == 0) {
		return 0;
	}
	w[k++] = 0xd10243ffu;                           /* sub sp, sp, #144 */
	w[k++] = 0xa90047f0u;                           /* stp x16, x17, [sp] */
	w[k++] = 0x58000151u;                           /* ldr x17, T+48 */
	w[k++] = 0x10ffffb0u;                           /* adr x16, T */
	w[k++] = 0xd61f0220u;                           /* br x17 */
	w[k++] = 0xa94047f0u;                           /* ldp x16, x17, [sp] */
	w[k++] = 0x910243ffu;                           /* add sp, sp, #144 */
	if ((w[k] = gsi_lse_b(at + 4 * k, site + 4)) == 0) {
		return 0;
	}
	k++;
	w[k++] = 0xa94047f0u;                           /* ldp x16, x17, [sp] */
	w[k++] = 0x910243ffu;                           /* add sp, sp, #144 */
	w[k++] = 0xd4001001u;                           /* svc #0x80 */
	if ((w[k] = gsi_lse_b(at + 4 * k, site + 4)) == 0) {
		return 0;
	}
	k++;
	w[k++] = (uint32_t)entry;
	w[k++] = (uint32_t)(entry >> 32);
	w[k++] = (uint32_t)(site + 4);
	w[k++] = (uint32_t)((site + 4) >> 32);
	return k;
}

static inline unsigned
gsi_lse_tramp(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	const int kind = gsi_lse_kind(insn);

	if (kind == GSI_LSE_NONE) {
		return gsi_lse_moved(insn, site, at, w);
	}
	if (kind == GSI_LSE_SVC) {
		return 0;       /* (gsi_lse_svc(), with the stub's entry) */
	}
	if (kind == GSI_LSE_JSCVT) {
		return gsi_lse_jscvt(insn, site, at, w);
	}
	if (kind == GSI_LSE_FP16) {
		return gsi_fp16_tramp(insn, site, at, w);
	}
	if (kind == GSI_LSE_COUNTER) {
		return gsi_lse_counter(insn, site, at, w);
	}
	if (kind == GSI_LSE_RCPC2) {
		return gsi_lse_rcpc2(insn, site, at, w);
	}
	if (kind != GSI_LSE_ATOMIC) {
		return 0;
	}
	if ((insn & 0xbfa07c00) == 0x08207c00) {
		return gsi_lse_casp(insn, site, at, w);
	}

	const unsigned size = insn >> 30, s = (insn >> 16) & 31, n = (insn >> 5) & 31, t = insn & 31;
	const bool x = size == 3, cas = (insn & 0x3fa07c00) == 0x08a07c00;
	/* (CAS: L acquires, o0 releases; LD<op> and SWP: A acquires, R releases) */
	const bool acq = cas ? (insn >> 22) & 1 : (insn >> 23) & 1;
	const bool rel = cas ? (insn >> 15) & 1 : (insn >> 22) & 1;
	/* (LD<op>'s operation: 0 ADD, 1 CLR, 2 EOR, 3 SET, 4 SMAX, 5 SMIN, 6 UMAX, 7 UMIN; 8 SWP) */
	const unsigned op = cas ? 0 : ((insn >> 15) & 1) ? 8 : (insn >> 12) & 7;
	const bool minmax = !cas && op >= 4 && op <= 7;
	unsigned tmp[5], k = 0;

	/* the registers: the old value; the new (LD<op>) or the comparison's (CAS); the status; the base, for sp's
	 * (moved by the frame); NZCV, for a comparison's */
	const unsigned want = 2 + (!cas && op != 8) + (n == 31) + minmax;
	if (gsi_lse_temps(want, s, n, t, tmp) != want) {
		return 0;
	}
	unsigned i = 0;
	const unsigned old = tmp[i++];
	const unsigned val = cas || op == 8 ? 0 : tmp[i++];     /* (LD<op>'s new value) */
	const unsigned st = tmp[i++];                           /* (the status; CAS's comparison first) */
	const unsigned base = n == 31 ? tmp[i++] : n;
	const unsigned flags = minmax ? tmp[i++] : 0;
	const unsigned bits = 8u << size;

	k = gsi_lse_save(w, k, tmp, want);
	if (n == 31) {
		w[k++] = gsi_lse_addi(base, 31, gsi_lse_frame(want));
	}
	if (minmax) {
		w[k++] = GSI_LSE_MRS_NZCV | flags;
	}
	const unsigned loop = k;
	unsigned fail = 0;
	w[k++] = gsi_lse_ldxr(size, acq, base, old);
	if (cas) {
		w[k++] = gsi_lse_alu(GSI_LSE_EOR, x, st, old, s);
		if (size < 2) {
			w[k++] = gsi_lse_uxt(bits, st, st);
		}
		fail = k;
		w[k++] = 0;                                     /* (cbnz st, fail: below) */
		w[k++] = gsi_lse_stxr(size, rel, st, base, t);
	} else if (op == 8) {
		w[k++] = gsi_lse_stxr(size, rel, st, base, s);
	} else {
		static const uint32_t alu[4] = { GSI_LSE_ADD, GSI_LSE_BIC, GSI_LSE_EOR, GSI_LSE_ORR };
		static const unsigned cond[4] = { GSI_LSE_GT, GSI_LSE_LT, GSI_LSE_HI, GSI_LSE_LO };
		if (!minmax) {
			w[k++] = gsi_lse_alu(alu[op], x, val, old, s);
		} else if (size >= 2) {
			w[k++] = gsi_lse_cmp(x, old, s);
			w[k++] = gsi_lse_csel(x, val, old, s, cond[op - 4]);
		} else if (op <= 5) {
			/* (signed bytes and halves: both sign-extended, compared, the one chosen stored; st is free) */
			w[k++] = gsi_lse_sxt(false, bits, st, s);
			w[k++] = gsi_lse_sxt(false, bits, val, old);
			w[k++] = gsi_lse_cmp(false, val, st);
			w[k++] = gsi_lse_csel(false, val, val, st, cond[op - 4]);
		} else {
			w[k++] = gsi_lse_uxt(bits, st, s);
			w[k++] = gsi_lse_cmp(false, old, st);
			w[k++] = gsi_lse_csel(false, val, old, st, cond[op - 4]);
		}
		w[k++] = gsi_lse_stxr(size, rel, st, base, val);
	}
	w[k] = gsi_lse_cbnz(false, st, (int)loop - (int)k);
	k++;
	if (cas) {
		w[k++] = 0x14000002u;                           /* b over the clrex */
		w[fail] = gsi_lse_cbnz(x, st, (int)k - (int)fail);
		w[k++] = GSI_LSE_CLREX;
		if (s != 31) {
			w[k++] = gsi_lse_mov(x, s, old);
		}
	} else {
		if (minmax) {
			w[k++] = GSI_LSE_MSR_NZCV | flags;
		}
		if (t != 31) {
			w[k++] = gsi_lse_mov(x, t, old);
		}
	}
	k = gsi_lse_restore(w, k, tmp, want);
	return gsi_lse_back(w, k, site, at);
}

/*
 * Objective-C's method cache, on processors without ARMv8.4's LSE2. A bucket is {IMP, SEL}, 16 bytes: cache_t::insert
 * fills an empty one ({0, 0}) with one STP, and objc_msgSend reads it with one LDP, taking the IMP when the SEL is
 * its own -- which is right where an aligned pair is one access (FEAT_LSE2, and every processor of Apple's), as
 * libobjc says it counts on. Before ARMv8.4 each register of the pair is an access of its own, and a processor reading
 * a bucket another fills can see its SEL with the IMP still 0: on redwood's Cortex-A55 and A78, a thread that reads a
 * bucket as another's STP fills it sees so 0.2 to 3 times in a hundred (workbench/gsi_objc_test.c's torn). objc_msgSend
 * then branches to 0 -- geod's signal 11 at pc 0, in -[NSURL description]'s message to relativeString, x9 and x1 the
 * same selector, x17 0, the bucket in the class's live table.
 *
 * A hit, in each copy of libobjc's message send in the cache (libobjcMsgSend*.dylib: objc_msgSend, objc_msgSendSuper2,
 * objc_msgLookup, objc_msgLookupSuper2), is
 *
 *	ldp  x17, x9, [x13], #-16
 *	cmp  x9, x1
 *	b.ne MISS
 *	eor  x10, x10, x1               (here)
 *	eor  x10, x10, x16
 *	br   x17                        (objc_msgSend's BRAB x17, x10; or objc_msgLookup's AUTIB x17, x10, a NOP, and
 *	...                              EOR x10, x17, x17, LSL #1, which sets x10 again)
 *	MISS: cbz x9, UNCACHED
 *
 * and the two EORs make the IMP's PAC modifier, which the image's code (arch/arm64/tools/pacstrip.c: BRAB is BR,
 * AUTIB a NOP) no longer uses. The first becomes CBZ x17, UNCACHED: a bucket read with its SEL and no IMP is taken as
 * the empty one it was a moment before -- a miss, the runtime's slow path, which looks the method up under its lock
 * and finds it cached or caches it. The other half torn (an IMP, the SEL still 0) is a miss already, and a bucket is
 * filled only once until the table is let go (cache_t's invariant), so an IMP read with its SEL is the right one.
 * cache_getImp's hit tests its IMP for 0 already (CBZ x0), and is not one of these.
 *
 * gsi_lse_objc_site(w, i, n): the CBZ for word i of the n of a page if it is such an EOR -- the sequence whole, the IMP
 * used as above, MISS's CBZ x9 within the page and UNCACHED within the CBZ's reach -- else 0.
 */
static inline int32_t
gsi_lse_imm19(uint32_t insn)
{
	return ((int32_t)(insn << 8)) >> 13;
}

static inline uint32_t
gsi_lse_objc_site(const uint32_t *w, unsigned i, unsigned n)
{
	if (w[i] != 0xca01014au || i < 3 || i + 3 >= n || w[i + 1] != 0xca10014au ||
	    (w[i - 3] & 0xfffffc1fu) != 0xa8ff2411u ||          /* ldp x17, x9, [xN], #-16 */
	    w[i - 2] != 0xeb01013fu ||                          /* cmp x9, x1 */
	    (w[i - 1] & 0xff00001fu) != 0x54000001u) {          /* b.ne */
		return 0;
	}
	const int32_t to_miss = gsi_lse_imm19(w[i - 1]);
	if (to_miss < 2 || (uint64_t)(i - 1) + (uint64_t)to_miss >= n) {
		return 0;
	}
	const unsigned miss = i - 1 + (unsigned)to_miss;
	if ((w[miss] & 0xff00001fu) != 0xb4000009u) {          /* cbz x9 */
		return 0;
	}
	const bool branch = w[i + 2] == 0xd61f0220u;            /* br x17 */
	const bool lookup = w[i + 2] == 0xd503201fu && w[i + 3] == 0xca11062au;  /* nop; eor x10, x17, x17, lsl #1 */
	if (!branch && !lookup) {
		return 0;
	}
	const int64_t d = (int64_t)miss + gsi_lse_imm19(w[miss]) - (int64_t)i;
	if (d < -(1 << 18) || d >= (1 << 18)) {
		return 0;
	}
	return 0xb4000000u | ((uint32_t)d & 0x7ffffu) << 5 | 17u;  /* cbz x17, UNCACHED */
}

#endif /* GSI_LSE_H */
