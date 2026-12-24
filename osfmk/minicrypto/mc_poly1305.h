/*
 * minicrypto: Poly1305 (RFC 8439, section 2.5), the one-time authenticator beside ChaCha20: mc_poly1305.c.
 */
#ifndef _MC_POLY1305_H_
#define _MC_POLY1305_H_

#include <stddef.h>
#include <stdint.h>

#define MC_POLY1305_KEY 32
#define MC_POLY1305_TAG 16

struct mc_poly1305 {
	uint64_t r[3];                  /* the multiplier, in pieces of 44, 44 and 42 bits */
	uint64_t h[3];                  /* the sum so far, the same */
	uint8_t pad[16];                /* added at the end */
	uint8_t part[16];               /* an unfinished block */
	uint32_t used;                  /* of it */
};

/* key: for one message only. Two messages under one key give it away. */
void mc_poly1305_init(struct mc_poly1305 *p, const uint8_t key[MC_POLY1305_KEY]);
void mc_poly1305_update(struct mc_poly1305 *p, const void *in, size_t nbytes);

/* zeros up to the next whole block, which the AEAD wants between its parts */
void mc_poly1305_pad(struct mc_poly1305 *p);

/* the tag; p is cleared */
void mc_poly1305_final(struct mc_poly1305 *p, uint8_t tag[MC_POLY1305_TAG]);

#endif /* _MC_POLY1305_H_ */
