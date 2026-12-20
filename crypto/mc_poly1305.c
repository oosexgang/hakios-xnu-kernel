/*
 * minicrypto: Poly1305 (RFC 8439, section 2.5), in time that does not depend on the key or the message.
 *
 * The message's blocks of 16 bytes are the coefficients of a polynomial, taken at a secret point r modulo 2^130 - 5. The
 * numbers are kept in three pieces of 44, 44 and 42 bits, so that three products of 64 by 64 bits add up in 128 without
 * carries in between, as Andrew Moon's poly1305-donna has them. What goes over 2^130 comes back times five; and since the
 * pieces add up to 130 bits while a product of two of them starts at 132, times twenty there.
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_priv.h>
#include <string.h>

#include "mc_poly1305.h"

#define M44     0xfffffffffffull
#define M42     0x3ffffffffffull
#define TOP     (1ull << 40)            /* 2^128 in the third piece: the bit a whole block has after its 16 bytes */

typedef unsigned __int128 uint128;

void
mc_poly1305_init(struct mc_poly1305 *p, const uint8_t key[MC_POLY1305_KEY])
{
	uint64_t low = cc_load64_le(key), high = cc_load64_le(key + 8);

	cc_clear(sizeof(*p), p);
	/* (with the RFC's bits cleared, its clamp, spread over the pieces) */
	low &= 0x0ffffffc0fffffffull;
	high &= 0x0ffffffc0ffffffcull;
	p->r[0] = low & M44;
	p->r[1] = (low >> 44 | high << 20) & M44;
	p->r[2] = high >> 24;
	memcpy(p->pad, key + 16, 16);
}

/* h = (h + block) * r for each of n blocks; top: the bit after the block, TOP or 0 where the block has it inside */
static void
poly1305_blocks(struct mc_poly1305 *p, const uint8_t *in, size_t n, uint64_t top)
{
	const uint64_t r0 = p->r[0], r1 = p->r[1], r2 = p->r[2], s1 = r1 * 20, s2 = r2 * 20;
	uint64_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2];

	for (; n > 0; n--, in += 16) {
		uint64_t low = cc_load64_le(in), high = cc_load64_le(in + 8);
		uint128 d0, d1, d2;

		h0 += low & M44;
		h1 += (low >> 44 | high << 20) & M44;
		h2 += high >> 24 | top;

		d0 = (uint128)h0 * r0 + (uint128)h1 * s2 + (uint128)h2 * s1;
		d1 = (uint128)h0 * r1 + (uint128)h1 * r0 + (uint128)h2 * s2;
		d2 = (uint128)h0 * r2 + (uint128)h1 * r1 + (uint128)h2 * r0;

		d1 += (uint64_t)(d0 >> 44);
		d2 += (uint64_t)(d1 >> 44);
		h0 = ((uint64_t)d0 & M44) + (uint64_t)(d2 >> 42) * 5;
		h1 = ((uint64_t)d1 & M44) + (h0 >> 44);
		h0 &= M44;
		h2 = (uint64_t)d2 & M42;
	}
	p->h[0] = h0;
	p->h[1] = h1;
	p->h[2] = h2;
}

void
mc_poly1305_update(struct mc_poly1305 *p, const void *data, size_t nbytes)
{
	const uint8_t *in = data;

	if (p->used != 0) {
		size_t n = nbytes < 16 - p->used ? nbytes : 16 - p->used;

		memcpy(p->part + p->used, in, n);
		p->used += (uint32_t)n;
		if (p->used < 16) {
			return;
		}
		poly1305_blocks(p, p->part, 1, TOP);
		p->used = 0;
		in += n;
		nbytes -= n;
	}
	poly1305_blocks(p, in, nbytes / 16, TOP);
	p->used = nbytes % 16;
	memcpy(p->part, in + (nbytes - p->used), p->used);
}

void
mc_poly1305_pad(struct mc_poly1305 *p)
{
	if (p->used != 0) {
		memset(p->part + p->used, 0, 16 - p->used);
		poly1305_blocks(p, p->part, 1, TOP);
		p->used = 0;
	}
}

void
mc_poly1305_final(struct mc_poly1305 *p, uint8_t tag[MC_POLY1305_TAG])
{
	uint64_t h0, h1, h2, g0, g1, g2, low, high, reduced;
	uint128 sum;

	if (p->used != 0) {
		p->part[p->used] = 1;
		memset(p->part + p->used + 1, 0, 15 - p->used);
		poly1305_blocks(p, p->part, 1, 0);
	}
	/* every piece within its bits: twice round is enough for what the last block leaves */
	h0 = p->h[0];
	h1 = p->h[1];
	h2 = p->h[2];
	for (int i = 0; i < 2; i++) {
		h1 += h0 >> 44;
		h0 &= M44;
		h2 += h1 >> 44;
		h1 &= M44;
		h0 += (h2 >> 42) * 5;
		h2 &= M42;
	}
	h1 += h0 >> 44;
	h0 &= M44;

	/* h - (2^130 - 5), taken if it is not below zero: by a mask, as everything here */
	g0 = h0 + 5;
	g1 = h1 + (g0 >> 44);
	g0 &= M44;
	g2 = h2 + (g1 >> 44);
	g1 &= M44;
	reduced = 0 - (g2 >> 42);
	h0 ^= (h0 ^ g0) & reduced;
	h1 ^= (h1 ^ g1) & reduced;
	h2 ^= (h2 ^ (g2 & M42)) & reduced;

	low = h0 | h1 << 44;
	high = h1 >> 20 | h2 << 24;
	sum = (uint128)low + cc_load64_le(p->pad);
	cc_store64_le((uint64_t)sum, tag);
	cc_store64_le(high + cc_load64_le(p->pad + 8) + (uint64_t)(sum >> 64), tag + 8);
	cc_clear(sizeof(*p), p);
}
