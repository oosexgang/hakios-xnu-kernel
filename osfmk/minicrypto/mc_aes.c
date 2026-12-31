/*
 * minicrypto: AES in ECB, CBC and CTR modes, in the descriptor format the
 * kernel's crypto interface expects (struct ccmode_*). The block cipher and
 * its key schedule are mc_aes_block.c.
 *
 * Checked at boot against FIPS-197 / OpenSSL vectors (mc_aes_selftest).
 */
#include <corecrypto/ccmode.h>
#include <corecrypto/ccmode_impl.h>
#include <corecrypto/ccaes.h>
#include <corecrypto/cc.h>
#include <corecrypto/cc_error.h>
#include <corecrypto/cc_priv.h>
#include <string.h>

#include "mc_aes.h"
#include "minicrypto.h"

/* ---------------------------------------------------------------- ECB --- */

static int
mc_ecb_encrypt_init(const struct ccmode_ecb *ecb __unused, ccecb_ctx *ctx, size_t key_nbytes, const void *key)
{
	return mc_aes_encrypt_key((struct mc_aes_key *)ctx, key_nbytes, key);
}

static int
mc_ecb_decrypt_init(const struct ccmode_ecb *ecb __unused, ccecb_ctx *ctx, size_t key_nbytes, const void *key)
{
	return mc_aes_decrypt_key((struct mc_aes_key *)ctx, key_nbytes, key);
}

/*
 * What the mode functions do with a context that holds no key: the output is
 * zeroed rather than left as it was, for a caller that ignores the error and
 * sends the buffer anyway (in place it would be the plaintext, in a fresh
 * buffer whatever memory was there before).
 */
int
mc_aes_refuse(size_t nbytes, void *out)
{
	cc_clear(nbytes, out);
	return CCMODE_INVALID_CALL_SEQUENCE;
}

static int
mc_ecb_encrypt(const ccecb_ctx *ctx, size_t nblocks, const void *in, void *out)
{
	const struct mc_aes_key *k = (const struct mc_aes_key *)ctx;

	if (!mc_aes_keyed(k)) {
		return mc_aes_refuse(nblocks * 16, out);
	}
	mc_aes_encrypt_blocks(k, in, out, nblocks);
	return 0;
}

static int
mc_ecb_decrypt(const ccecb_ctx *ctx, size_t nblocks, const void *in, void *out)
{
	const struct mc_aes_key *k = (const struct mc_aes_key *)ctx;

	if (!mc_aes_keyed(k)) {
		return mc_aes_refuse(nblocks * 16, out);
	}
	mc_aes_decrypt_blocks(k, in, out, nblocks);
	return 0;
}

const struct ccmode_ecb mc_aes_ecb_encrypt = {
	.size = sizeof(struct mc_aes_key),
	.block_size = 16,
	.init = mc_ecb_encrypt_init,
	.ecb = mc_ecb_encrypt,
};

const struct ccmode_ecb mc_aes_ecb_decrypt = {
	.size = sizeof(struct mc_aes_key),
	.block_size = 16,
	.init = mc_ecb_decrypt_init,
	.ecb = mc_ecb_decrypt,
};

/* ---------------------------------------------------------------- CBC --- */

static int
mc_cbc_encrypt_init(const struct ccmode_cbc *cbc __unused, cccbc_ctx *ctx, size_t key_len, const void *key)
{
	return mc_aes_encrypt_key((struct mc_aes_key *)ctx, key_len, key);
}

static int
mc_cbc_decrypt_init(const struct ccmode_cbc *cbc __unused, cccbc_ctx *ctx, size_t key_len, const void *key)
{
	return mc_aes_decrypt_key((struct mc_aes_key *)ctx, key_len, key);
}

static int
mc_cbc_encrypt(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks, const void *in, void *out)
{
	const struct mc_aes_key *k = (const struct mc_aes_key *)ctx;
	const uint8_t *i = in;
	uint8_t *o = out, *chain = (uint8_t *)iv;

	if (!mc_aes_keyed(k)) {
		return mc_aes_refuse(nblocks * 16, out);
	}
	for (; nblocks > 0; nblocks--, i += 16, o += 16) {
		mc_xor(chain, chain, i, 16);
		mc_aes_encrypt_blocks(k, chain, chain, 1);
		memcpy(o, chain, 16);
	}
	return 0;
}

static int
mc_cbc_decrypt(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks, const void *in, void *out)
{
	const struct mc_aes_key *k = (const struct mc_aes_key *)ctx;
	const uint8_t *i = in;
	uint8_t *o = out, *chain = (uint8_t *)iv;
	uint8_t cipher[16 * MC_AES_AT_ONCE];

	if (!mc_aes_keyed(k)) {
		return mc_aes_refuse(nblocks * 16, out);
	}
	/* (each block needs only the cipher text before it, so many can be decrypted at once) */
	while (nblocks > 0) {
		size_t n = nblocks < MC_AES_AT_ONCE ? nblocks : MC_AES_AT_ONCE;

		memcpy(cipher, i, 16 * n);      /* in and out may be the same buffer */
		mc_aes_decrypt_blocks(k, cipher, o, n);
		mc_xor(o, o, chain, 16);
		mc_xor(o + 16, o + 16, cipher, 16 * (n - 1));
		memcpy(chain, cipher + 16 * (n - 1), 16);
		nblocks -= n;
		i += 16 * n;
		o += 16 * n;
	}
	return 0;
}

const struct ccmode_cbc mc_aes_cbc_encrypt = {
	.size = sizeof(struct mc_aes_key),
	.block_size = 16,
	.init = mc_cbc_encrypt_init,
	.cbc = mc_cbc_encrypt,
};

const struct ccmode_cbc mc_aes_cbc_decrypt = {
	.size = sizeof(struct mc_aes_key),
	.block_size = 16,
	.init = mc_cbc_decrypt_init,
	.cbc = mc_cbc_decrypt,
};

/* ---------------------------------------------------------------- CTR --- */

struct mc_aes_ctr {
	struct mc_aes_key key;
	uint8_t  counter[16];       /* 128-bit big-endian counter */
	uint8_t  stream[16];
	uint32_t used;              /* bytes of stream[] already consumed */
};

/* n counters one after the other into blocks, the last one left in counter */
static void
mc_ctr_counters(uint8_t counter[16], uint8_t *blocks, size_t n)
{
	uint64_t high = cc_load64_be(counter), low = cc_load64_be(counter + 8);

	for (; n > 0; n--, blocks += 16) {
		cc_store64_be(high, blocks);
		cc_store64_be(low, blocks + 8);
		high += ++low == 0;
	}
	cc_store64_be(high, counter);
	cc_store64_be(low, counter + 8);
}

static int
mc_ctr_setctr(const struct ccmode_ctr *mode __unused, ccctr_ctx *ctx, const void *ctr)
{
	struct mc_aes_ctr *c = (struct mc_aes_ctr *)ctx;
	memcpy(c->counter, ctr, 16);
	c->used = 16;
	return 0;
}

static int
mc_ctr_init(const struct ccmode_ctr *mode, ccctr_ctx *ctx, size_t key_len, const void *key, const void *iv)
{
	struct mc_aes_ctr *c = (struct mc_aes_ctr *)ctx;
	int rc = mc_aes_encrypt_key(&c->key, key_len, key);
	if (rc != 0) {
		/* the keystream left from an earlier key goes too */
		cc_clear(sizeof(*c), c);
		return rc;
	}
	return mc_ctr_setctr(mode, ctx, iv);
}

static int
mc_ctr_crypt(ccctr_ctx *ctx, size_t nbytes, const void *in, void *out)
{
	struct mc_aes_ctr *c = (struct mc_aes_ctr *)ctx;
	const uint8_t *i = in;
	uint8_t *o = out, stream[16 * MC_AES_AT_ONCE];

	if (!mc_aes_keyed(&c->key)) {
		return mc_aes_refuse(nbytes, out);
	}
	/* what is left of the last block's stream */
	for (; nbytes > 0 && c->used < 16; nbytes--) {
		*o++ = *i++ ^ c->stream[c->used++];
	}
	/* whole blocks, many at once */
	while (nbytes >= 16) {
		size_t n = nbytes / 16 < MC_AES_AT_ONCE ? nbytes / 16 : MC_AES_AT_ONCE;

		mc_ctr_counters(c->counter, stream, n);
		mc_aes_encrypt_blocks(&c->key, stream, stream, n);
		mc_xor(o, i, stream, 16 * n);
		nbytes -= 16 * n;
		i += 16 * n;
		o += 16 * n;
	}
	/* a part of one, its stream kept for the next call */
	if (nbytes > 0) {
		mc_ctr_counters(c->counter, c->stream, 1);
		mc_aes_encrypt_blocks(&c->key, c->stream, c->stream, 1);
		for (c->used = 0; nbytes > 0; nbytes--) {
			*o++ = *i++ ^ c->stream[c->used++];
		}
	}
	cc_clear(sizeof(stream), stream);
	return 0;
}

const struct ccmode_ctr mc_aes_ctr_crypt = {
	.size = sizeof(struct mc_aes_ctr),
	.block_size = 1,
	.ecb_block_size = 16,
	.init = mc_ctr_init,
	.setctr = mc_ctr_setctr,
	.ctr = mc_ctr_crypt,
};

/* ---------------------------------------------------------- self test --- */

/* Returns a description of the first failing check, or NULL if all pass. */
const char *
mc_aes_selftest(void)
{
	static const uint8_t key[32] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f };
	static const uint8_t iv[16] = { 0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff };
	static const uint8_t plain[48] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a, 0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51 };
	static const uint8_t ecb128[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };   /* FIPS 197 C.1 */
	static const uint8_t ecb256[16] = { 0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf, 0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89 };   /* FIPS 197 C.3 */
	static const uint8_t cbc128[48] = { 0x77, 0x02, 0xfc, 0x9b, 0x71, 0xc6, 0x3d, 0x26, 0xa2, 0xf0, 0x9d, 0xf5, 0xc4, 0x45, 0x10, 0x2a, 0x12, 0x4e, 0x7d, 0x18, 0xd9, 0x0f, 0xb7, 0x68, 0x47, 0x71, 0xd3, 0xb9, 0x5b, 0x9b, 0x45, 0xcd, 0x56, 0x95, 0x95, 0xd6, 0xeb, 0x0c, 0x39, 0x43, 0x74, 0xf8, 0x70, 0x7e, 0xa5, 0x3e, 0xe7, 0x03 };      /* OpenSSL */
	static const uint8_t ctr256[40] = { 0x92, 0x11, 0xef, 0xbe, 0x67, 0xc3, 0xe6, 0xbc, 0xd2, 0xf0, 0x4c, 0xef, 0x8c, 0xef, 0x8d, 0xeb, 0xa1, 0x9e, 0xc5, 0xa2, 0xdf, 0x6a, 0xab, 0x57, 0x87, 0x9a, 0x2b, 0x30, 0x39, 0xe4, 0x91, 0xa4, 0x37, 0x41, 0xab, 0x0c, 0x0a, 0x1b, 0x59, 0x04 };      /* OpenSSL */
	struct mc_aes_key k, d;         /* to encrypt with, to decrypt with */
	struct mc_aes_ctr c;
	uint8_t chain[16], out[48];

	mc_aes_encrypt_key(&k, 16, key);
	mc_aes_decrypt_key(&d, 16, key);
	mc_aes_encrypt_blocks(&k, plain, out, 1);
	if (memcmp(out, ecb128, 16) != 0) {
		return "aes-128 encrypt";
	}
	mc_aes_decrypt_blocks(&d, ecb128, out, 1);
	if (memcmp(out, plain, 16) != 0) {
		return "aes-128 decrypt";
	}
	mc_aes_encrypt_key(&k, 32, key);
	mc_aes_decrypt_key(&d, 32, key);
	mc_aes_encrypt_blocks(&k, plain, out, 1);
	if (memcmp(out, ecb256, 16) != 0) {
		return "aes-256 encrypt";
	}
	mc_aes_decrypt_blocks(&d, ecb256, out, 1);
	if (memcmp(out, plain, 16) != 0) {
		return "aes-256 decrypt";
	}

	mc_aes_encrypt_key(&k, 16, key);
	mc_aes_decrypt_key(&d, 16, key);
	memcpy(chain, iv, 16);
	mc_cbc_encrypt((const cccbc_ctx *)&k, (cccbc_iv *)chain, 3, plain, out);
	if (memcmp(out, cbc128, 48) != 0) {
		return "aes-128-cbc encrypt";
	}
	memcpy(chain, iv, 16);
	mc_cbc_decrypt((const cccbc_ctx *)&d, (cccbc_iv *)chain, 3, out, out); /* in place */
	if (memcmp(out, plain, 48) != 0) {
		return "aes-128-cbc decrypt";
	}

	mc_ctr_init(&mc_aes_ctr_crypt, (ccctr_ctx *)&c, 32, key, iv);
	mc_ctr_crypt((ccctr_ctx *)&c, 7, plain, out);          /* uneven pieces */
	mc_ctr_crypt((ccctr_ctx *)&c, 33, plain + 7, out + 7);
	if (memcmp(out, ctr256, 40) != 0) {
		return "aes-256-ctr";
	}
	return NULL;
}
