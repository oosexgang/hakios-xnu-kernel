/*
 * minicrypto: the AES block cipher (mc_aes_block.c), for the modes over it (mc_aes.c and the mc_aes_*.c beside it).
 */
#ifndef _MC_AES_H_
#define _MC_AES_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MC_AES_BLOCK    16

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

/* What a mode does with a context that holds no key: the output zeroed, an error returned (mc_aes.c). */
int mc_aes_refuse(size_t nbytes, void *out);

#endif /* _MC_AES_H_ */
