/*
 * minicrypto: GHASH (NIST SP 800-38D 6.4), the hash under AES-GCM: mc_ghash.c.
 */
#ifndef _MC_GHASH_H_
#define _MC_GHASH_H_

#include <stddef.h>
#include <stdint.h>

/* how many blocks share one reduction with the processor's multiplication */
#define MC_GHASH_POWERS 8

/* a 128-bit element as GHASH has it: the block's bytes as a big-endian number */
struct mc_ghash_el {
	uint64_t high, low;
};

/* the hash key H and its powers: power[i] is H^(i + 1). Made from the secret key, so cleared with it. */
struct mc_ghash_key {
	struct mc_ghash_el power[MC_GHASH_POWERS];
};

void mc_ghash_init(struct mc_ghash_key *k, const uint8_t h[16]);

/* y = (y + block) * H for each of n blocks */
void mc_ghash_blocks(const struct mc_ghash_key *k, struct mc_ghash_el *y, const uint8_t *in, size_t n);

/* the same over nbytes, the last block filled up with zeros */
void mc_ghash_padded(const struct mc_ghash_key *k, struct mc_ghash_el *y, const uint8_t *in, size_t nbytes);

void mc_ghash_out(const struct mc_ghash_el *y, uint8_t out[16]);

#endif /* _MC_GHASH_H_ */
