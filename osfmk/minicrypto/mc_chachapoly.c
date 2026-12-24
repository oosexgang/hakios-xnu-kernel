/*
 * minicrypto: ChaCha20-Poly1305 (RFC 8439, section 2.8), encryption that also proves nothing was changed, for a processor
 * without AES instructions as good as AES-GCM is for one with them. Behind the kernel's table of calls for it
 * (struct ccchacha20poly1305_fns), which IPsec's chacha20-poly1305 uses (RFC 7634).
 *
 * As with GCM (mc_aes_gcm.c): a call out of its order is refused, a nonce is spent once its message has a tag, the tag is
 * compared in constant time, and decrypted text must not be used before verify has said 0.
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_error.h>
#include <corecrypto/cc_priv.h>
#include <stdbool.h>
#include <string.h>

#include "mc_aes.h"             /* mc_xor */
#include "mc_chachapoly.h"
#include "mc_poly1305.h"
#include "minicrypto.h"

enum ccp_state {
	CCP_NO_KEY,             /* zeroed memory is a context without a key */
	CCP_KEYED,              /* wants a nonce */
	CCP_AAD,                /* takes additional data, then text */
	CCP_ENCRYPT,
	CCP_DECRYPT,
	CCP_DONE,               /* has given its tag: wants a reset */
};

/* chacha20 blocks made at once */
#define CCP_AT_ONCE     8

/* in the place of corecrypto's own context, which a caller has allocated and does not look into */
struct mc_ccp {
	uint8_t key[32];
	uint8_t nonce[12];
	uint32_t counter;               /* of the next block */
	uint8_t stream[64];             /* of the block the text is in the middle of */
	struct mc_poly1305 mac;
	uint64_t aad_nbytes, text_nbytes;
	uint32_t state;
};

_Static_assert(sizeof(struct mc_ccp) <= sizeof(ccchacha20poly1305_ctx), "the caller's context has no room for ours");
_Static_assert(_Alignof(struct mc_ccp) <= _Alignof(ccchacha20poly1305_ctx), "nor the alignment");

#define CCP(ctx)        ((struct mc_ccp *)(void *)(ctx))

int
mc_ccp_init(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx, const uint8_t *key)
{
	struct mc_ccp *c = CCP(ctx);

	cc_clear(sizeof(*ctx), ctx);
	memcpy(c->key, key, sizeof(c->key));
	c->state = CCP_KEYED;
	return 0;
}

int
mc_ccp_reset(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx)
{
	struct mc_ccp *c = CCP(ctx);

	if (c->state == CCP_NO_KEY || c->state > CCP_DONE) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	/* (everything but the key) */
	cc_clear(sizeof(*c) - sizeof(c->key), (uint8_t *)c + sizeof(c->key));
	c->state = CCP_KEYED;
	return 0;
}

int
mc_ccp_setnonce(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx, const uint8_t *nonce)
{
	struct mc_ccp *c = CCP(ctx);
	uint8_t first[64];

	if (c->state != CCP_KEYED) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	memcpy(c->nonce, nonce, sizeof(c->nonce));
	/* 2.6: the block with the number 0 is the authenticator's key; the text begins at 1 */
	mc_chacha20_blocks(c->key, 0, c->nonce, first, 1);
	mc_poly1305_init(&c->mac, first);
	cc_clear(sizeof(first), first);
	c->counter = 1;
	c->state = CCP_AAD;
	return 0;
}

/* Nothing in the kernel calls it, and corecrypto's header does not say which bytes it counts in: not guessed at. */
int
mc_ccp_incnonce(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx __unused,
    uint8_t *nonce __unused)
{
	return CCMODE_NOT_SUPPORTED;
}

int
mc_ccp_aad(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx, size_t nbytes, const void *aad)
{
	struct mc_ccp *c = CCP(ctx);

	if (c->state != CCP_AAD) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	if (nbytes > 0) {
		mc_poly1305_update(&c->mac, aad, nbytes);
		c->aad_nbytes += nbytes;
	}
	return 0;
}

static int
ccp_crypt(struct mc_ccp *c, size_t nbytes, const uint8_t *in, uint8_t *out, enum ccp_state way)
{
	uint8_t stream[64 * CCP_AT_ONCE];
	size_t n;

	if (c->state != CCP_AAD && c->state != (uint32_t)way) {
		cc_clear(nbytes, out);          /* (a caller that does not look at the answer sends no plain text) */
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	if (nbytes > CCCHACHA20POLY1305_TEXT_MAX_NBYTES - c->text_nbytes) {
		cc_clear(nbytes, out);
		return CCMODE_INVALID_INPUT;
	}
	if (c->state == CCP_AAD) {
		mc_poly1305_pad(&c->mac);
		c->state = way;
	}
	if (way == CCP_DECRYPT) {
		mc_poly1305_update(&c->mac, in, nbytes);        /* (before, since it may be decrypted in place) */
	}
	for (size_t left = nbytes; left > 0; left -= n, in += n, out += n) {
		size_t at = c->text_nbytes % 64;

		if (at != 0 || left < 64) {
			n = left < 64 - at ? left : 64 - at;
			if (at == 0) {
				mc_chacha20_blocks(c->key, c->counter++, c->nonce, c->stream, 1);
			}
			mc_xor(out, in, c->stream + at, n);
		} else {
			n = left / 64 < CCP_AT_ONCE ? left / 64 : CCP_AT_ONCE;
			mc_chacha20_blocks(c->key, c->counter, c->nonce, stream, n);
			c->counter += (uint32_t)n;
			n *= 64;
			mc_xor(out, in, stream, n);
		}
		if (way == CCP_ENCRYPT) {
			mc_poly1305_update(&c->mac, out, n);
		}
		c->text_nbytes += n;
	}
	cc_clear(sizeof(stream), stream);
	return 0;
}

int
mc_ccp_encrypt(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx, size_t nbytes,
    const void *in, void *out)
{
	return ccp_crypt(CCP(ctx), nbytes, in, out, CCP_ENCRYPT);
}

int
mc_ccp_decrypt(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx, size_t nbytes,
    const void *in, void *out)
{
	return ccp_crypt(CCP(ctx), nbytes, in, out, CCP_DECRYPT);
}

/* the tag of everything so far; the context is done */
static int
ccp_tag(struct mc_ccp *c, uint8_t tag[16], enum ccp_state way)
{
	uint8_t lengths[16];

	if (c->state != CCP_AAD && c->state != (uint32_t)way) {
		return CCMODE_INVALID_CALL_SEQUENCE;
	}
	mc_poly1305_pad(&c->mac);
	cc_store64_le(c->aad_nbytes, lengths);
	cc_store64_le(c->text_nbytes, lengths + 8);
	mc_poly1305_update(&c->mac, lengths, sizeof(lengths));
	mc_poly1305_final(&c->mac, tag);
	c->state = CCP_DONE;
	return 0;
}

int
mc_ccp_finalize(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx, uint8_t *tag)
{
	return ccp_tag(CCP(ctx), tag, CCP_ENCRYPT);
}

int
mc_ccp_verify(const struct ccchacha20poly1305_info *info __unused, ccchacha20poly1305_ctx *ctx, const uint8_t *tag)
{
	uint8_t right[16];
	int rc = ccp_tag(CCP(ctx), right, CCP_DECRYPT);

	if (rc == 0) {
		rc = cc_cmp_safe(sizeof(right), right, tag) == 0 ? 0 : CCMODE_INTEGRITY_FAILURE;
		cc_clear(sizeof(right), right);
	}
	return rc;
}

/* RFC 8439, section 2.8.2 */
const char *
mc_chachapoly_selftest(void)
{
	static const uint8_t nonce[12] = { 0x07, 0x00, 0x00, 0x00, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47 };
	static const uint8_t aad[12] = { 0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7 };
	static const char text[] = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
	    "sunscreen would be it.";
	static const uint8_t cipher[16] = {
		0xd3, 0x1a, 0x8d, 0x34, 0x64, 0x8e, 0x60, 0xdb, 0x7b, 0x86, 0xaf, 0xbc, 0x53, 0xef, 0x7e, 0xc2,
	};
	static const uint8_t tag[16] = {
		0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a, 0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91,
	};
	ccchacha20poly1305_ctx ctx;
	uint8_t key[32], out[sizeof(text) - 1], got[16];

	for (int i = 0; i < 32; i++) {
		key[i] = (uint8_t)(0x80 + i);
	}
	mc_ccp_init(NULL, &ctx, key);
	mc_ccp_setnonce(NULL, &ctx, nonce);
	mc_ccp_aad(NULL, &ctx, sizeof(aad), aad);
	mc_ccp_encrypt(NULL, &ctx, sizeof(out), text, out);
	if (mc_ccp_finalize(NULL, &ctx, got) != 0 || memcmp(got, tag, sizeof(tag)) != 0 || memcmp(out, cipher, sizeof(cipher)) != 0) {
		return "chacha20-poly1305 encrypt";
	}
	mc_ccp_reset(NULL, &ctx);
	mc_ccp_setnonce(NULL, &ctx, nonce);
	mc_ccp_aad(NULL, &ctx, sizeof(aad), aad);
	mc_ccp_decrypt(NULL, &ctx, sizeof(out), out, out);
	if (mc_ccp_verify(NULL, &ctx, tag) != 0 || memcmp(out, text, sizeof(out)) != 0) {
		return "chacha20-poly1305 decrypt";
	}
	return NULL;
}
