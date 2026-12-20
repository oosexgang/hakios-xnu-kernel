/*
 * minicrypto: AES-XTS (IEEE 1619, NIST SP 800-38E), what storage is encrypted with, in the descriptor format the kernel's
 * crypto interface expects (struct ccmode_xts). Whole blocks only, as that interface has them: no cipher text stealing.
 *
 * A sector is enciphered block by block, each between two additions of a tweak: the sector's number under the second key,
 * times alpha for each block further on.
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_error.h>
#include <corecrypto/cc_priv.h>
#include <corecrypto/ccmode_impl.h>
#include <string.h>

#include "mc_aes.h"
#include "minicrypto.h"

/* SP 800-38E: no more than 2^20 blocks under one tweak */
#define XTS_MAX_BLOCKS  (1u << 20)
#define XTS_TWEAK_SET   0x74776b21u

struct mc_aes_xts {
	struct mc_aes_key data;
	struct mc_aes_key tweak;        /* to encrypt with, whichever way the data goes */
};

struct mc_xts_tweak {
	uint64_t low, high;             /* the 128-bit value, little-endian as the standard has it */
	uint32_t blocks;                /* done under this tweak so far */
	uint32_t set;                   /* XTS_TWEAK_SET once it holds one (the caller gives memory of any content) */
};

static int
xts_init(struct mc_aes_xts *x, size_t key_nbytes, const void *data_key, const void *tweak_key,
    int (*data_schedule)(struct mc_aes_key *, size_t, const uint8_t *))
{
	int rc;

	/* (AES-192 is not one of XTS's; and with two keys that are the same the scheme is broken, FIPS 140's rule) */
	if (key_nbytes != 16 && key_nbytes != 32) {
		rc = CCERR_PARAMETER;
	} else if (cc_cmp_safe(key_nbytes, data_key, tweak_key) == 0) {
		rc = CCERR_XTS_KEYS_EQUAL;
	} else {
		rc = data_schedule(&x->data, key_nbytes, data_key);
		if (rc == 0) {
			rc = mc_aes_encrypt_key(&x->tweak, key_nbytes, tweak_key);
		}
	}
	if (rc != 0) {
		cc_clear(sizeof(*x), x);
	}
	return rc;
}

static int
xts_encrypt_init(const struct ccmode_xts *xts __unused, ccxts_ctx *ctx, size_t key_nbytes, const void *data_key,
    const void *tweak_key)
{
	return xts_init((struct mc_aes_xts *)ctx, key_nbytes, data_key, tweak_key, mc_aes_encrypt_key);
}

static int
xts_decrypt_init(const struct ccmode_xts *xts __unused, ccxts_ctx *ctx, size_t key_nbytes, const void *data_key,
    const void *tweak_key)
{
	return xts_init((struct mc_aes_xts *)ctx, key_nbytes, data_key, tweak_key, mc_aes_decrypt_key);
}

/* (the same without an answer: a key it does not take leaves a context that refuses everything) */
static void
xts_encrypt_key_sched(const struct ccmode_xts *xts, ccxts_ctx *ctx, size_t key_nbytes, const void *data_key,
    const void *tweak_key)
{
	(void)xts_encrypt_init(xts, ctx, key_nbytes, data_key, tweak_key);
}

static void
xts_decrypt_key_sched(const struct ccmode_xts *xts, ccxts_ctx *ctx, size_t key_nbytes, const void *data_key,
    const void *tweak_key)
{
	(void)xts_decrypt_init(xts, ctx, key_nbytes, data_key, tweak_key);
}

static int
xts_set_tweak(const ccxts_ctx *ctx, ccxts_tweak *tweak, const void *iv)
{
	const struct mc_aes_xts *x = (const struct mc_aes_xts *)ctx;
	struct mc_xts_tweak *t = (struct mc_xts_tweak *)tweak;
	uint8_t first[MC_AES_BLOCK];

	if (!mc_aes_keyed(&x->tweak)) {
		cc_clear(sizeof(*t), t);
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	mc_aes_encrypt_blocks(&x->tweak, iv, first, 1);
	t->low = cc_load64_le(first);
	t->high = cc_load64_le(first + 8);
	t->blocks = 0;
	t->set = XTS_TWEAK_SET;
	cc_clear(sizeof(first), first);
	return 0;
}

/* n tweaks one after the other into out, the next one left in t */
static void
xts_tweaks(struct mc_xts_tweak *t, uint8_t *out, size_t n)
{
	for (; n > 0; n--, out += MC_AES_BLOCK) {
		uint64_t carry = 0 - (t->high >> 63);   /* (a mask, not a branch: the tweak is a secret) */

		cc_store64_le(t->low, out);
		cc_store64_le(t->high, out + 8);
		t->high = t->high << 1 | t->low >> 63;
		t->low = t->low << 1 ^ (carry & 0x87);
	}
}

static void *
xts_crypt(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out,
    void (*blocks)(const struct mc_aes_key *, const uint8_t *, uint8_t *, size_t))
{
	const struct mc_aes_xts *x = (const struct mc_aes_xts *)ctx;
	struct mc_xts_tweak *t = (struct mc_xts_tweak *)tweak;
	uint8_t tweaks[MC_AES_BLOCK * MC_AES_AT_ONCE];
	const uint8_t *i = in;
	uint8_t *o = out;

	if (!mc_aes_keyed(&x->data) || t->set != XTS_TWEAK_SET || nblocks > XTS_MAX_BLOCKS - t->blocks) {
		(void)mc_aes_refuse(nblocks * MC_AES_BLOCK, out);
		return NULL;
	}
	t->blocks += (uint32_t)nblocks;
	while (nblocks > 0) {
		size_t n = nblocks < MC_AES_AT_ONCE ? nblocks : MC_AES_AT_ONCE, bytes = n * MC_AES_BLOCK;

		xts_tweaks(t, tweaks, n);
		mc_xor(o, i, tweaks, bytes);
		blocks(&x->data, o, o, n);
		mc_xor(o, o, tweaks, bytes);
		nblocks -= n;
		i += bytes;
		o += bytes;
	}
	cc_clear(sizeof(tweaks), tweaks);
	return tweak;
}

static void *
xts_encrypt(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out)
{
	return xts_crypt(ctx, tweak, nblocks, in, out, mc_aes_encrypt_blocks);
}

static void *
xts_decrypt(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out)
{
	return xts_crypt(ctx, tweak, nblocks, in, out, mc_aes_decrypt_blocks);
}

const struct ccmode_xts mc_aes_xts_encrypt = {
	.size = sizeof(struct mc_aes_xts),
	.tweak_size = sizeof(struct mc_xts_tweak),
	.block_size = MC_AES_BLOCK,
	.init = xts_encrypt_init,
	.key_sched = xts_encrypt_key_sched,
	.set_tweak = xts_set_tweak,
	.xts = xts_encrypt,
};

const struct ccmode_xts mc_aes_xts_decrypt = {
	.size = sizeof(struct mc_aes_xts),
	.tweak_size = sizeof(struct mc_xts_tweak),
	.block_size = MC_AES_BLOCK,
	.init = xts_decrypt_init,
	.key_sched = xts_decrypt_key_sched,
	.set_tweak = xts_set_tweak,
	.xts = xts_decrypt,
};

/* IEEE 1619-2007, annex B, vector 4's first two blocks (AES-128, sector 0, the text 00 01 02 ...): tweaks past the first */
const char *
mc_aes_xts_selftest(void)
{
	static const uint8_t key1[16] = {
		0x27, 0x18, 0x28, 0x18, 0x28, 0x45, 0x90, 0x45, 0x23, 0x53, 0x60, 0x28, 0x74, 0x71, 0x35, 0x26,
	};
	static const uint8_t key2[16] = {
		0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93, 0x23, 0x84, 0x62, 0x64, 0x33, 0x83, 0x27, 0x95,
	};
	static const uint8_t cipher[32] = {
		0x27, 0xa7, 0x47, 0x9b, 0xef, 0xa1, 0xd4, 0x76, 0x48, 0x9f, 0x30, 0x8c, 0xd4, 0xcf, 0xa6, 0xe2,
		0xa9, 0x6e, 0x4b, 0xbe, 0x32, 0x08, 0xff, 0x25, 0x28, 0x7d, 0xd3, 0x81, 0x96, 0x16, 0xe8, 0x9c,
	};
	static const uint8_t sector[16];
	struct mc_aes_xts x;
	struct mc_xts_tweak t;
	uint8_t plain[32], out[32];

	for (int i = 0; i < 32; i++) {
		plain[i] = (uint8_t)i;
	}
	xts_encrypt_init(&mc_aes_xts_encrypt, (ccxts_ctx *)&x, 16, key1, key2);
	xts_set_tweak((ccxts_ctx *)&x, (ccxts_tweak *)&t, sector);
	xts_encrypt((ccxts_ctx *)&x, (ccxts_tweak *)&t, 2, plain, out);
	if (memcmp(out, cipher, sizeof(cipher)) != 0) {
		return "aes-128-xts encrypt";
	}
	xts_decrypt_init(&mc_aes_xts_decrypt, (ccxts_ctx *)&x, 16, key1, key2);
	xts_set_tweak((ccxts_ctx *)&x, (ccxts_tweak *)&t, sector);
	xts_decrypt((ccxts_ctx *)&x, (ccxts_tweak *)&t, 2, out, out);
	if (memcmp(out, plain, sizeof(plain)) != 0) {
		return "aes-128-xts decrypt";
	}
	return NULL;
}
