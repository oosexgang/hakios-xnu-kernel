/*
 * minicrypto: CBC with ciphertext stealing, for a text that is no whole number of blocks and must not grow: the variant
 * of Kerberos (RFC 3962 section 5, RFC 2040 section 8), CS3 of SP 800-38A's addendum. The last two blocks always change
 * places, also when the last one is whole. Over any of the CBC modes the kernel has.
 */
#include <corecrypto/cc.h>
#include <corecrypto/cc_priv.h>
#include <corecrypto/ccmode_impl.h>
#include <stdbool.h>
#include <string.h>

#include "mc_aes.h"
#include "minicrypto.h"

#define CTS_MAX_BLOCK   16

/*
 * How many bytes the last block has, 1 to a whole one; 0 for what cannot be stolen from: one block or less (the
 * contract), or a mode whose blocks are none of CBC's.
 */
static size_t
cts_last(const struct ccmode_cbc *cbc, size_t nbytes)
{
	size_t block = cbc->block_size;

	if ((block != 8 && block != CTS_MAX_BLOCK) || nbytes <= block) {
		return 0;
	}
	return (nbytes - 1) % block + 1;
}

/* What is returned is how many bytes were written: all, or none and zeros in their place. */
static size_t
cts_done(bool good, size_t nbytes, void *out)
{
	if (!good) {
		cc_clear(nbytes, out);
	}
	return good ? nbytes : 0;
}

/* in and out are the same buffer or do not overlap; iv is left at the block Kerberos chains the next text from */
size_t
mc_cts3_encrypt(const struct ccmode_cbc *cbc, cccbc_ctx *ctx, cccbc_iv *iv, size_t nbytes, const void *in, void *out)
{
	const size_t block = cbc->block_size, last = cts_last(cbc, nbytes), whole = nbytes - last;
	const uint8_t *i = in;
	uint8_t *o = out, tail[CTS_MAX_BLOCK] CC_ALIGNED(8) = { 0 };
	bool good;

	if (last == 0) {
		return cts_done(false, nbytes, out);
	}
	/* the last block is padded with zeros and enciphered after the others, then goes before the one it was chained to */
	memcpy(tail, i + whole, last);
	good = cbc->cbc(ctx, iv, whole / block, i, o) == 0 && cbc->cbc(ctx, iv, 1, tail, tail) == 0;
	memcpy(o + whole, o + whole - block, last);
	memcpy(o + whole - block, tail, block);
	cc_clear(sizeof(tail), tail);
	return cts_done(good, nbytes, out);
}

size_t
mc_cts3_decrypt(const struct ccmode_cbc *cbc, cccbc_ctx *ctx, cccbc_iv *iv, size_t nbytes, const void *in, void *out)
{
	const size_t block = cbc->block_size, last = cts_last(cbc, nbytes), before = nbytes - last - block;
	const uint8_t *i = in;
	uint8_t *o = out;
	uint8_t zero[CTS_MAX_BLOCK] CC_ALIGNED(8) = { 0 }, final[CTS_MAX_BLOCK] CC_ALIGNED(8), stolen[CTS_MAX_BLOCK] CC_ALIGNED(8);
	bool good;

	if (last == 0) {
		return cts_done(false, nbytes, out);
	}
	good = before == 0 || cbc->cbc(ctx, iv, before / block, i, o) == 0;
	/*
	 * The first of the two is the padded block's. Deciphered with nothing chained to it, it is that block's text over
	 * the other's cipher text, and under the zeros of the padding the cipher text itself: the part that was not sent.
	 */
	memcpy(final, i + before, block);
	memcpy(stolen, i + before + block, last);
	good &= cbc->cbc(ctx, (cccbc_iv *)zero, 1, final, final) == 0;
	memcpy(stolen + last, final + last, block - last);
	mc_xor(final, final, stolen, last);
	memcpy(zero, i + before, block);                /* (the next text's, if there is one) */
	good &= cbc->cbc(ctx, iv, 1, stolen, o + before) == 0;
	memcpy(o + before + block, final, last);
	memcpy(iv, zero, block);
	cc_clear(sizeof(final), final);
	cc_clear(sizeof(stolen), stolen);
	return cts_done(good, nbytes, out);
}

/* RFC 3962 appendix B: 17 bytes and 48; the second of them in place, and back */
const char *
mc_cts_selftest(void)
{
	static const uint8_t key[16] = "chicken teriyaki";
	static const uint8_t text[48] = "I would like the General Gau's Chicken, please, ";
	static const uint8_t want17[17] = {
		0xc6, 0x35, 0x35, 0x68, 0xf2, 0xbf, 0x8c, 0xb4, 0xd8, 0xa5, 0x80, 0x36, 0x2d, 0xa7, 0xff, 0x7f, 0x97,
	};
	static const uint8_t want48[48] = {
		0x97, 0x68, 0x72, 0x68, 0xd6, 0xec, 0xcc, 0xc0, 0xc0, 0x7b, 0x25, 0xe2, 0x5e, 0xcf, 0xe5, 0x84,
		0x9d, 0xad, 0x8b, 0xbb, 0x96, 0xc4, 0xcd, 0xc0, 0x3b, 0xc1, 0x03, 0xe1, 0xa1, 0x94, 0xbb, 0xd8,
		0x39, 0x31, 0x25, 0x23, 0xa7, 0x86, 0x62, 0xd5, 0xbe, 0x7f, 0xcb, 0xcc, 0x98, 0xeb, 0xf5, 0xa8,
	};
	struct mc_aes_key k, d;
	uint8_t iv[16] CC_ALIGNED(8) = { 0 }, out[48];

	mc_aes_encrypt_key(&k, sizeof(key), key);
	mc_aes_decrypt_key(&d, sizeof(key), key);
	if (mc_cts3_encrypt(&mc_aes_cbc_encrypt, (cccbc_ctx *)&k, (cccbc_iv *)iv, 17, text, out) != 17 ||
	    memcmp(out, want17, 17) != 0) {
		return "aes-128-cts encrypt";
	}
	memset(iv, 0, sizeof(iv));
	if (mc_cts3_decrypt(&mc_aes_cbc_decrypt, (cccbc_ctx *)&d, (cccbc_iv *)iv, 17, out, out) != 17 ||
	    memcmp(out, text, 17) != 0) {
		return "aes-128-cts decrypt";
	}
	memset(iv, 0, sizeof(iv));
	memcpy(out, text, sizeof(out));
	if (mc_cts3_encrypt(&mc_aes_cbc_encrypt, (cccbc_ctx *)&k, (cccbc_iv *)iv, 48, out, out) != 48 ||
	    memcmp(out, want48, 48) != 0) {
		return "aes-128-cts encrypt, whole blocks";
	}
	return NULL;
}
