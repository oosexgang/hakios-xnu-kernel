/*
 * minicrypto: AES-GCM (NIST SP 800-38D), encryption that also proves nothing was changed, in the descriptor format the
 * kernel's crypto interface expects (struct ccmode_gcm). IPsec's aes-gcm uses it.
 *
 * The calls come in an order, kept in `state', and one out of it is refused: key, IV, additional data, text, end; then
 * reset and the next IV. Two things a caller cannot be let do, since either gives the key of the hash away: encrypt again
 * under an IV that has been used (a finished context takes no more text, and wants a new IV after a reset), and more text
 * than 2^32 - 2 blocks under one (the counter would come round).
 *
 * The expected tag is compared in constant time. A caller that decrypts gets its text before that and must not use it
 * until finalize has said 0: the interface works on pieces, so there is no other way round.
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_error.h>
#include <corecrypto/cc_priv.h>
#include <corecrypto/ccmode.h>
#include <corecrypto/ccmode_impl.h>
#include <string.h>

#include "mc_aes.h"
#include "mc_ghash.h"
#include "minicrypto.h"

enum gcm_state {
	GCM_NO_KEY,             /* zeroed memory is a context without a key */
	GCM_KEYED,              /* wants an IV */
	GCM_AAD,                /* takes additional data, then text */
	GCM_TEXT,               /* takes text */
	GCM_DONE,               /* has given its tag: wants a reset */
};

struct mc_aes_gcm {
	struct mc_aes_key key;
	struct mc_ghash_key hash;
	struct mc_ghash_el y;           /* the hash so far */
	uint8_t first[16];              /* the first counter block: its stream closes the tag */
	uint32_t counter;               /* the last 32 bits of the counter block to come */
	uint8_t stream[16];             /* of the block the text is in the middle of */
	uint8_t part[16];               /* the additional data's or the cipher text's unfinished block, for the hash */
	uint64_t aad_nbytes, text_nbytes;
	uint32_t state;
	uint32_t own_iv;                /* the context counts the IV itself (init_with_iv): set_iv is refused */
};

#define GCM(ctx)        ((struct mc_aes_gcm *)(ctx))

static bool
gcm_in(const struct mc_aes_gcm *g, enum gcm_state from, enum gcm_state to)
{
	return mc_aes_keyed(&g->key) && g->state >= (uint32_t)from && g->state <= (uint32_t)to;
}

static int
gcm_init(const struct ccmode_gcm *mode __unused, ccgcm_ctx *ctx, size_t key_nbytes, const void *key)
{
	struct mc_aes_gcm *g = GCM(ctx);
	uint8_t h[16] = { 0 };
	int rc;

	cc_clear(sizeof(*g), g);
	rc = mc_aes_encrypt_key(&g->key, key_nbytes, key);
	if (rc != 0) {
		return rc;
	}
	mc_aes_encrypt_blocks(&g->key, h, h, 1);
	mc_ghash_init(&g->hash, h);
	cc_clear(sizeof(h), h);
	g->state = GCM_KEYED;
	return 0;
}

static int
gcm_reset(ccgcm_ctx *ctx)
{
	struct mc_aes_gcm *g = GCM(ctx);

	if (!gcm_in(g, GCM_KEYED, GCM_DONE)) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	cc_clear(sizeof(g->y), &g->y);
	cc_clear(sizeof(g->stream), g->stream);
	cc_clear(sizeof(g->part), g->part);
	if (!g->own_iv) {
		cc_clear(sizeof(g->first), g->first);
	}
	g->aad_nbytes = g->text_nbytes = 0;
	g->state = GCM_KEYED;
	return 0;
}

/* g->first is there: the text's counters begin after it */
static void
gcm_start(struct mc_aes_gcm *g)
{
	g->counter = cc_load32_be(g->first + 12) + 1;
	g->state = GCM_AAD;
}

static int
gcm_set_iv(ccgcm_ctx *ctx, size_t iv_nbytes, const void *iv)
{
	struct mc_aes_gcm *g = GCM(ctx);
	struct mc_ghash_el y = { 0 };
	uint8_t length[16] = { 0 };

	if (!gcm_in(g, GCM_KEYED, GCM_KEYED) || g->own_iv) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	if (iv_nbytes == 0) {
		return CCMODE_INVALID_INPUT;
	}
	if (iv_nbytes == CCGCM_IV_NBYTES) {
		memcpy(g->first, iv, CCGCM_IV_NBYTES);
		cc_store32_be(1, g->first + 12);
	} else {
		mc_ghash_padded(&g->hash, &y, iv, iv_nbytes);
		cc_store64_be((uint64_t)iv_nbytes * 8, length + 8);
		mc_ghash_blocks(&g->hash, &y, length, 1);
		mc_ghash_out(&y, g->first);
	}
	gcm_start(g);
	return 0;
}

/* more bytes for the hash, `before' of the same kind hashed or kept in g->part already; a whole block is hashed at once */
static void
gcm_hash(struct mc_aes_gcm *g, uint64_t before, const uint8_t *in, size_t nbytes)
{
	size_t have = before % 16;

	if (have != 0) {
		size_t n = nbytes < 16 - have ? nbytes : 16 - have;

		memcpy(g->part + have, in, n);
		if (have + n < 16) {
			return;
		}
		mc_ghash_blocks(&g->hash, &g->y, g->part, 1);
		in += n;
		nbytes -= n;
	}
	mc_ghash_blocks(&g->hash, &g->y, in, nbytes / 16);
	memcpy(g->part, in + (nbytes & ~(size_t)15), nbytes % 16);
}

/* the unfinished block of `total' bytes, filled up with zeros */
static void
gcm_hash_rest(struct mc_aes_gcm *g, uint64_t total)
{
	if (total % 16 != 0) {
		memset(g->part + total % 16, 0, 16 - total % 16);
		mc_ghash_blocks(&g->hash, &g->y, g->part, 1);
	}
}

static int
gcm_aad(ccgcm_ctx *ctx, size_t nbytes, const void *in)
{
	struct mc_aes_gcm *g = GCM(ctx);

	if (!gcm_in(g, GCM_AAD, GCM_AAD)) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	if (nbytes > (1ull << 61) - 1 - g->aad_nbytes) {
		return CCMODE_INVALID_INPUT;
	}
	if (nbytes > 0) {
		gcm_hash(g, g->aad_nbytes, in, nbytes);
		g->aad_nbytes += nbytes;
	}
	return 0;
}

/* n counter blocks one after the other into out */
static void
gcm_counters(struct mc_aes_gcm *g, uint8_t *out, size_t n)
{
	for (; n > 0; n--, out += 16) {
		memcpy(out, g->first, 12);
		cc_store32_be(g->counter++, out + 12);
	}
}

static int
gcm_crypt(ccgcm_ctx *ctx, size_t nbytes, const void *in, void *out, bool decrypt)
{
	struct mc_aes_gcm *g = GCM(ctx);
	uint8_t stream[16 * MC_AES_AT_ONCE];
	const uint8_t *i = in;
	uint8_t *o = out;
	size_t n;

	if (!gcm_in(g, GCM_AAD, GCM_TEXT)) {
		return mc_aes_refuse(nbytes, out);
	}
	if (nbytes > CCGCM_TEXT_MAX_NBYTES - g->text_nbytes) {
		(void)mc_aes_refuse(nbytes, out);
		return CCMODE_INVALID_INPUT;
	}
	if (g->state == GCM_AAD) {
		gcm_hash_rest(g, g->aad_nbytes);
		g->state = GCM_TEXT;
	}
	/* (the cipher text is what is hashed: before it is decrypted, which may be in place, or after it was made) */
	while (nbytes > 0) {
		size_t at = g->text_nbytes % 16;

		if (at != 0 || nbytes < 16) {
			n = nbytes < 16 - at ? nbytes : 16 - at;
			if (at == 0) {
				gcm_counters(g, g->stream, 1);
				mc_aes_encrypt_blocks(&g->key, g->stream, g->stream, 1);
			}
			if (decrypt) {
				gcm_hash(g, g->text_nbytes, i, n);
			}
			mc_xor(o, i, g->stream + at, n);
		} else {
			n = nbytes / 16 < MC_AES_AT_ONCE ? nbytes / 16 : MC_AES_AT_ONCE;
			gcm_counters(g, stream, n);
			mc_aes_encrypt_blocks(&g->key, stream, stream, n);
			n *= 16;
			if (decrypt) {
				gcm_hash(g, g->text_nbytes, i, n);
			}
			mc_xor(o, i, stream, n);
		}
		if (!decrypt) {
			gcm_hash(g, g->text_nbytes, o, n);
		}
		g->text_nbytes += n;
		nbytes -= n;
		i += n;
		o += n;
	}
	cc_clear(sizeof(stream), stream);
	return 0;
}

static int
gcm_encrypt(ccgcm_ctx *ctx, size_t nbytes, const void *in, void *out)
{
	return gcm_crypt(ctx, nbytes, in, out, false);
}

static int
gcm_decrypt(ccgcm_ctx *ctx, size_t nbytes, const void *in, void *out)
{
	return gcm_crypt(ctx, nbytes, in, out, true);
}

/* the tag of everything so far; the context is done */
static int
gcm_tag(struct mc_aes_gcm *g, size_t tag_nbytes, uint8_t tag[16])
{
	uint8_t last[16];

	if (!gcm_in(g, GCM_AAD, GCM_TEXT)) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	/* SP 800-38D 5.2.1.2: 12 to 16 bytes, and 8 or 4 for the uses that allow for it */
	if (tag_nbytes > 16) {
		return CCMODE_TAG_LENGTH_REQUEST_TOO_LONG;
	}
	if (tag_nbytes < 12 && tag_nbytes != 8 && tag_nbytes != 4) {
		return CCMODE_TAG_LENGTH_TOO_SHORT;
	}
	gcm_hash_rest(g, g->state == GCM_AAD ? g->aad_nbytes : g->text_nbytes);
	cc_store64_be(g->aad_nbytes * 8, last);
	cc_store64_be(g->text_nbytes * 8, last + 8);
	mc_ghash_blocks(&g->hash, &g->y, last, 1);
	mc_ghash_out(&g->y, tag);
	mc_aes_encrypt_blocks(&g->key, g->first, last, 1);
	mc_xor(tag, tag, last, 16);
	cc_clear(sizeof(last), last);
	g->state = GCM_DONE;
	return 0;
}

static int
gcm_encrypt_finalize(ccgcm_ctx *ctx, size_t tag_nbytes, void *tag)
{
	uint8_t full[16];
	int rc = gcm_tag(GCM(ctx), tag_nbytes, full);

	if (rc == 0) {
		memcpy(tag, full, tag_nbytes);
		cc_clear(sizeof(full), full);
	}
	return rc;
}

/* tag: the one that came with the text */
static int
gcm_decrypt_finalize(ccgcm_ctx *ctx, size_t tag_nbytes, void *tag)
{
	uint8_t full[16];
	int rc = gcm_tag(GCM(ctx), tag_nbytes, full);

	if (rc == 0) {
		rc = cc_cmp_safe(tag_nbytes, full, tag) == 0 ? 0 : CCMODE_INTEGRITY_FAILURE;
		cc_clear(sizeof(full), full);           /* (the right tag for a forged text is not for anybody) */
	}
	return rc;
}

const struct ccmode_gcm mc_aes_gcm_encrypt = {
	.size = sizeof(struct mc_aes_gcm),
	.encdec = CCMODE_GCM_ENCRYPTOR,
	.block_size = 1,
	.init = gcm_init,
	.set_iv = gcm_set_iv,
	.gmac = gcm_aad,
	.gcm = gcm_encrypt,
	.finalize = gcm_encrypt_finalize,
	.reset = gcm_reset,
};

const struct ccmode_gcm mc_aes_gcm_decrypt = {
	.size = sizeof(struct mc_aes_gcm),
	.encdec = CCMODE_GCM_DECRYPTOR,
	.block_size = 1,
	.init = gcm_init,
	.set_iv = gcm_set_iv,
	.gmac = gcm_aad,
	.gcm = gcm_decrypt,
	.finalize = gcm_decrypt_finalize,
	.reset = gcm_reset,
};

/* A context that counts its IVs itself (RFC 4106's way for IPsec): 4 bytes that stay, then a counter of 8. */
int
mc_aes_gcm_init_with_iv(const struct ccmode_gcm *mode, ccgcm_ctx *ctx, size_t key_nbytes, const void *key, const void *iv)
{
	int rc = mode->init(mode, ctx, key_nbytes, key);

	if (rc == 0) {
		rc = mode->set_iv(ctx, CCGCM_IV_NBYTES, iv);
	}
	if (rc == 0) {
		GCM(ctx)->own_iv = 1;
	}
	return rc;
}

/* The next IV, also given to the caller, who sends it along. */
int
mc_aes_gcm_inc_iv(const struct ccmode_gcm *mode __unused, ccgcm_ctx *ctx, void *iv)
{
	struct mc_aes_gcm *g = GCM(ctx);

	if (!gcm_in(g, GCM_KEYED, GCM_KEYED) || !g->own_iv) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	cc_store64_be(cc_load64_be(g->first + 4) + 1, g->first + 4);
	memcpy(iv, g->first, CCGCM_IV_NBYTES);
	gcm_start(g);
	return 0;
}

/* Test case 4 of the GCM submission (McGrew and Viega): AES-128, 60 bytes of text, 20 of additional data */
const char *
mc_aes_gcm_selftest(void)
{
	static const uint8_t key[16] = {
		0xfe, 0xff, 0xe9, 0x92, 0x86, 0x65, 0x73, 0x1c, 0x6d, 0x6a, 0x8f, 0x94, 0x67, 0x30, 0x83, 0x08,
	};
	static const uint8_t iv[12] = { 0xca, 0xfe, 0xba, 0xbe, 0xfa, 0xce, 0xdb, 0xad, 0xde, 0xca, 0xf8, 0x88 };
	static const uint8_t aad[20] = {
		0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef, 0xfe, 0xed, 0xfa, 0xce, 0xde, 0xad, 0xbe, 0xef,
		0xab, 0xad, 0xda, 0xd2,
	};
	static const uint8_t plain[60] = {
		0xd9, 0x31, 0x32, 0x25, 0xf8, 0x84, 0x06, 0xe5, 0xa5, 0x59, 0x09, 0xc5, 0xaf, 0xf5, 0x26, 0x9a,
		0x86, 0xa7, 0xa9, 0x53, 0x15, 0x34, 0xf7, 0xda, 0x2e, 0x4c, 0x30, 0x3d, 0x8a, 0x31, 0x8a, 0x72,
		0x1c, 0x3c, 0x0c, 0x95, 0x95, 0x68, 0x09, 0x53, 0x2f, 0xcf, 0x0e, 0x24, 0x49, 0xa6, 0xb5, 0x25,
		0xb1, 0x6a, 0xed, 0xf5, 0xaa, 0x0d, 0xe6, 0x57, 0xba, 0x63, 0x7b, 0x39,
	};
	static const uint8_t cipher[60] = {
		0x42, 0x83, 0x1e, 0xc2, 0x21, 0x77, 0x74, 0x24, 0x4b, 0x72, 0x21, 0xb7, 0x84, 0xd0, 0xd4, 0x9c,
		0xe3, 0xaa, 0x21, 0x2f, 0x2c, 0x02, 0xa4, 0xe0, 0x35, 0xc1, 0x7e, 0x23, 0x29, 0xac, 0xa1, 0x2e,
		0x21, 0xd5, 0x14, 0xb2, 0x54, 0x66, 0x93, 0x1c, 0x7d, 0x8f, 0x6a, 0x5a, 0xac, 0x84, 0xaa, 0x05,
		0x1b, 0xa3, 0x0b, 0x39, 0x6a, 0x0a, 0xac, 0x97, 0x3d, 0x58, 0xe0, 0x91,
	};
	static const uint8_t tag[16] = {
		0x5b, 0xc9, 0x4f, 0xbc, 0x32, 0x21, 0xa5, 0xdb, 0x94, 0xfa, 0xe9, 0x5a, 0xe7, 0x12, 0x1a, 0x47,
	};
	struct mc_aes_gcm g;
	ccgcm_ctx *ctx = (ccgcm_ctx *)&g;
	uint8_t out[60], got[16];

	gcm_init(&mc_aes_gcm_encrypt, ctx, sizeof(key), key);
	gcm_set_iv(ctx, sizeof(iv), iv);
	gcm_aad(ctx, sizeof(aad), aad);
	gcm_encrypt(ctx, sizeof(plain), plain, out);
	if (gcm_encrypt_finalize(ctx, sizeof(got), got) != 0 || memcmp(out, cipher, sizeof(cipher)) != 0 ||
	    memcmp(got, tag, sizeof(tag)) != 0) {
		return "aes-128-gcm encrypt";
	}
	gcm_reset(ctx);
	gcm_set_iv(ctx, sizeof(iv), iv);
	gcm_aad(ctx, sizeof(aad), aad);
	gcm_decrypt(ctx, sizeof(out), out, out);
	if (gcm_decrypt_finalize(ctx, sizeof(got), got) != 0 || memcmp(out, plain, sizeof(plain)) != 0) {
		return "aes-128-gcm decrypt";
	}
	return NULL;
}
