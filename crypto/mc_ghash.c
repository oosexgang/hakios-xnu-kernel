/*
 * minicrypto: GHASH (NIST SP 800-38D 6.4), in time that does not depend on the key or the data.
 *
 * A multiplication in GF(2^128) modulo x^128 + x^7 + x^2 + x + 1. The usual fast way in C is a table of multiples of H
 * looked up by the text, which the cache gives away as it does AES's S-box. Two forms without one:
 *
 *   PMULL, where the processor has it: the 64-bit multiplication without carries. Eight blocks are multiplied by H^8 ... H
 *   and added up before the one reduction;
 *   plain C that makes the same product out of ordinary multiplications of every fourth bit, whose carries die in the
 *   three bits of room between (Thomas Pornin's way in BearSSL's ghash_ctmul64, described in its documentation).
 *
 * GHASH numbers a block's bits from the left, so a block read as a big-endian number is the polynomial backwards. The
 * product of two such numbers is the product backwards too, one bit lower than it should be: the shift in reduce().
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_priv.h>
#include <string.h>

#include "mc_cpu.h"
#include "mc_ghash.h"

#if MC_ARM64
#include <arm_neon.h>
#endif

/* the 256-bit product v[0] (lowest) ... v[3], or a sum of some, to the element it is */
static inline struct mc_ghash_el
reduce(uint64_t v0, uint64_t v1, uint64_t v2, uint64_t v3)
{
	v3 = v3 << 1 | v2 >> 63;
	v2 = v2 << 1 | v1 >> 63;
	v1 = v1 << 1 | v0 >> 63;
	v0 = v0 << 1;
	/* x^128 = x^7 + x^2 + x + 1, twice: the lowest word into the two above it, then the next */
	v2 ^= v0 ^ v0 >> 1 ^ v0 >> 2 ^ v0 >> 7;
	v1 ^= v0 << 63 ^ v0 << 62 ^ v0 << 57;
	v3 ^= v1 ^ v1 >> 1 ^ v1 >> 2 ^ v1 >> 7;
	v2 ^= v1 << 63 ^ v1 << 62 ^ v1 << 57;
	return (struct mc_ghash_el){ .high = v3, .low = v2 };
}

/* ---------------------------------------------------------------- plain C --- */

/* the low 64 bits of a * b without carries */
static inline uint64_t
mul_low(uint64_t a, uint64_t b)
{
	const uint64_t m0 = 0x1111111111111111ull, m1 = m0 << 1, m2 = m0 << 2, m3 = m0 << 3;
	uint64_t a0 = a & m0, a1 = a & m1, a2 = a & m2, a3 = a & m3;
	uint64_t b0 = b & m0, b1 = b & m1, b2 = b & m2, b3 = b & m3;

	/* (sixteen bits of one set meet at most in one place: a sum of 16 fits the four bits it has) */
	return ((a0 * b0 ^ a1 * b3 ^ a2 * b2 ^ a3 * b1) & m0) |
	       ((a0 * b1 ^ a1 * b0 ^ a2 * b3 ^ a3 * b2) & m1) |
	       ((a0 * b2 ^ a1 * b1 ^ a2 * b0 ^ a3 * b3) & m2) |
	       ((a0 * b3 ^ a1 * b2 ^ a2 * b1 ^ a3 * b0) & m3);
}

static inline uint64_t
reverse(uint64_t x)
{
	x = (x & 0x5555555555555555ull) << 1 | (x >> 1 & 0x5555555555555555ull);
	x = (x & 0x3333333333333333ull) << 2 | (x >> 2 & 0x3333333333333333ull);
	x = (x & 0x0f0f0f0f0f0f0f0full) << 4 | (x >> 4 & 0x0f0f0f0f0f0f0f0full);
	return __builtin_bswap64(x);
}

/* the high 64 bits: the low ones of the product of both backwards, backwards again, one bit down */
static inline uint64_t
mul_high(uint64_t a, uint64_t b)
{
	return reverse(mul_low(reverse(a), reverse(b))) >> 1;
}

static struct mc_ghash_el
plain_mul(struct mc_ghash_el a, struct mc_ghash_el b)
{
	/* Karatsuba: three products of 64 bits for the four there are */
	uint64_t am = a.high ^ a.low, bm = b.high ^ b.low;
	uint64_t l0 = mul_low(a.low, b.low), l1 = mul_high(a.low, b.low);
	uint64_t h0 = mul_low(a.high, b.high), h1 = mul_high(a.high, b.high);
	uint64_t m0 = mul_low(am, bm) ^ l0 ^ h0, m1 = mul_high(am, bm) ^ l1 ^ h1;

	return reduce(l0, l1 ^ m0, h0 ^ m1, h1);
}

static void
plain_blocks(const struct mc_ghash_key *k, struct mc_ghash_el *y, const uint8_t *in, size_t n)
{
	for (; n > 0; n--, in += 16) {
		y->high ^= cc_load64_be(in);
		y->low ^= cc_load64_be(in + 8);
		*y = plain_mul(*y, k->power[0]);
	}
}

/* ------------------------------------------------------------------ PMULL --- */
#if MC_ARM64

MC_TARGET_AES
static void
pmull_blocks(const struct mc_ghash_key *k, struct mc_ghash_el *y, const uint8_t *in, size_t n)
{
	while (n > 0) {
		size_t some = n < MC_GHASH_POWERS ? n : MC_GHASH_POWERS;
		uint64x2_t l = vdupq_n_u64(0), h = l, m = l;

		for (size_t i = 0; i < some; i++, in += 16) {
			const struct mc_ghash_el *p = &k->power[some - 1 - i];
			uint64_t high = cc_load64_be(in), low = cc_load64_be(in + 8);

			if (i == 0) {
				high ^= y->high;
				low ^= y->low;
			}
			l = veorq_u64(l, vreinterpretq_u64_p128(vmull_p64((poly64_t)low, (poly64_t)p->low)));
			h = veorq_u64(h, vreinterpretq_u64_p128(vmull_p64((poly64_t)high, (poly64_t)p->high)));
			m = veorq_u64(m, vreinterpretq_u64_p128(vmull_p64((poly64_t)(high ^ low),
			    (poly64_t)(p->high ^ p->low))));
		}
		m = veorq_u64(m, veorq_u64(l, h));
		*y = reduce(vgetq_lane_u64(l, 0), vgetq_lane_u64(l, 1) ^ vgetq_lane_u64(m, 0),
		    vgetq_lane_u64(h, 0) ^ vgetq_lane_u64(m, 1), vgetq_lane_u64(h, 1));
		n -= some;
	}
}

#define HAVE_PMULL      (mc_cpu.pmull)
#else
#define HAVE_PMULL      false
#define pmull_blocks    plain_blocks
#endif

/* ------------------------------------------------------------------------- */

void
mc_ghash_init(struct mc_ghash_key *k, const uint8_t h[16])
{
	k->power[0].high = cc_load64_be(h);
	k->power[0].low = cc_load64_be(h + 8);
	/* (the powers are for PMULL alone, and made all the same: what a key holds does not depend on the processor) */
	for (int i = 1; i < MC_GHASH_POWERS; i++) {
		k->power[i] = plain_mul(k->power[i - 1], k->power[0]);
	}
}

void
mc_ghash_blocks(const struct mc_ghash_key *k, struct mc_ghash_el *y, const uint8_t *in, size_t n)
{
	if (HAVE_PMULL) {
		pmull_blocks(k, y, in, n);
	} else {
		plain_blocks(k, y, in, n);
	}
}

void
mc_ghash_padded(const struct mc_ghash_key *k, struct mc_ghash_el *y, const uint8_t *in, size_t nbytes)
{
	uint8_t last[16] = { 0 };

	mc_ghash_blocks(k, y, in, nbytes / 16);
	if (nbytes % 16 != 0) {
		memcpy(last, in + (nbytes & ~(size_t)15), nbytes % 16);
		mc_ghash_blocks(k, y, last, 1);
		cc_clear(sizeof(last), last);
	}
}

void
mc_ghash_out(const struct mc_ghash_el *y, uint8_t out[16])
{
	cc_store64_be(y->high, out);
	cc_store64_be(y->low, out + 8);
}
