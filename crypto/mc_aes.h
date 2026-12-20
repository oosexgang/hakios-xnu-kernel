/*
 * minicrypto: the AES block cipher (mc_aes_block.c), for the modes over it (mc_aes.c and the mc_aes_*.c beside it).
 */
#ifndef _MC_AES_H_
#define _MC_AES_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MC_AES_BLOCK    16

/* how many blocks a mode hands over together, where it can: enough to keep the AES instructions busy, little stack */
#define MC_AES_AT_ONCE  16

struct mc_aes_key {
	uint8_t  rk[240];           /* (rounds + 1) round keys of 16 bytes, in the order they are used */
	uint32_t rounds;
};

/*
 * A context only counts as keyed when its round count is one AES has. Callers
 * do not all check what init returned (ESP's key schedule does not), and a
 * context that was never keyed -- zeroed memory, or one whose key had a length
 * AES does not take -- would otherwise run zero rounds and hand the plaintext
 * back as the ciphertext.
 */
static inline bool
mc_aes_keyed(const struct mc_aes_key *k)
{
	return k->rounds == 10 || k->rounds == 12 || k->rounds == 14;
}

/* The key schedule for one direction: a key made for encrypting decrypts nothing, and the other way round. CCERR_PARAMETER,
 * and the context cleared, for a length that is not 16, 24 or 32. */
int mc_aes_encrypt_key(struct mc_aes_key *k, size_t key_len, const uint8_t *key);
int mc_aes_decrypt_key(struct mc_aes_key *k, size_t key_len, const uint8_t *key);

/* n blocks, each on its own (ECB): in and out are the same buffer or do not overlap. k is keyed. */
void mc_aes_encrypt_blocks(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n);
void mc_aes_decrypt_blocks(const struct mc_aes_key *k, const uint8_t *in, uint8_t *out, size_t n);

/* out = a ^ b, n bytes; out may be a or b. Eight bytes at a time, which the compiler makes sixteen of. */
static inline void
mc_xor(uint8_t *out, const uint8_t *a, const uint8_t *b, size_t n)
{
	for (; n >= 8; n -= 8, out += 8, a += 8, b += 8) {
		uint64_t x, y;

		memcpy(&x, a, 8);
		memcpy(&y, b, 8);
		x ^= y;
		memcpy(out, &x, 8);
	}
	for (size_t i = 0; i < n; i++) {
		out[i] = a[i] ^ b[i];
	}
}

/* What a mode does with a context that holds no key: the output zeroed, an error returned (mc_aes.c). */
int mc_aes_refuse(size_t nbytes, void *out);

#endif /* _MC_AES_H_ */
