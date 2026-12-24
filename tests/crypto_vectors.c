/*
 * The kernel's ciphers as plain calls for crypto_vectors.py: one message each, the text and the additional data in two
 * pieces cut where the caller says. Host code.
 */
#include <corecrypto/ccchacha20poly1305.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccmode.h>
#include <string.h>

#include "mc_chachapoly.h"
#include "mc_cpu.h"
#include "minicrypto.h"

struct mc_cpu mc_cpu;

/* which forms of the code the next calls take: the portable ones, or the processor's instructions */
void
cv_instructions(int on)
{
	mc_cpu = (struct mc_cpu){ .aes = on, .pmull = on, .sha1 = on, .sha256 = on, .sha512 = on };
}

/* 0, or what refused. tag: written when encrypting, compared when decrypting. */
int
cv_aes_gcm(int decrypt, size_t key_len, const uint8_t *key, size_t iv_len, const uint8_t *iv, size_t aad_len,
    const uint8_t *aad, size_t len, const uint8_t *in, uint8_t *out, size_t cut, uint8_t *tag, size_t tag_len)
{
	const struct ccmode_gcm *m = decrypt ? &mc_aes_gcm_decrypt : &mc_aes_gcm_encrypt;
	ccgcm_ctx_decl(m->size, c);
	size_t aad_cut = cut < aad_len ? cut : aad_len;
	int rc = m->init(m, c, key_len, key);

	cut = cut < len ? cut : len;
	rc = rc ? rc : m->set_iv(c, iv_len, iv);
	rc = rc ? rc : m->gmac(c, aad_cut, aad);
	rc = rc ? rc : m->gmac(c, aad_len - aad_cut, aad + aad_cut);
	rc = rc ? rc : m->gcm(c, cut, in, out);
	rc = rc ? rc : m->gcm(c, len - cut, in + cut, out + cut);
	return rc ? rc : m->finalize(c, tag_len, tag);
}

int
cv_chacha20_poly1305(int decrypt, const uint8_t *key, const uint8_t *nonce, size_t aad_len, const uint8_t *aad, size_t len,
    const uint8_t *in, uint8_t *out, size_t cut, uint8_t *tag)
{
	ccchacha20poly1305_ctx c;
	size_t aad_cut = cut < aad_len ? cut : aad_len;
	int rc = mc_ccp_init(NULL, &c, key);

	cut = cut < len ? cut : len;
	rc = rc ? rc : mc_ccp_setnonce(NULL, &c, nonce);
	rc = rc ? rc : mc_ccp_aad(NULL, &c, aad_cut, aad);
	rc = rc ? rc : mc_ccp_aad(NULL, &c, aad_len - aad_cut, aad + aad_cut);
	if (decrypt) {
		rc = rc ? rc : mc_ccp_decrypt(NULL, &c, cut, in, out);
		rc = rc ? rc : mc_ccp_decrypt(NULL, &c, len - cut, in + cut, out + cut);
		return rc ? rc : mc_ccp_verify(NULL, &c, tag);
	}
	rc = rc ? rc : mc_ccp_encrypt(NULL, &c, cut, in, out);
	rc = rc ? rc : mc_ccp_encrypt(NULL, &c, len - cut, in + cut, out + cut);
	return rc ? rc : mc_ccp_finalize(NULL, &c, tag);
}

/* len: whole blocks */
int
cv_aes_xts(int decrypt, size_t key_len, const uint8_t *key, const uint8_t *tweak_key, const uint8_t *iv, size_t len,
    const uint8_t *in, uint8_t *out, size_t cut)
{
	const struct ccmode_xts *m = decrypt ? &mc_aes_xts_decrypt : &mc_aes_xts_encrypt;
	ccxts_ctx_decl(m->size, c);
	ccxts_tweak_decl(m->tweak_size, t);
	size_t blocks = len / 16, first = cut < blocks ? cut : blocks;
	int rc = m->init(m, c, key_len, key, tweak_key);

	rc = rc ? rc : m->set_tweak(c, t, iv);
	if (rc == 0 && (m->xts(c, t, first, in, out) == NULL ||
	    m->xts(c, t, blocks - first, in + 16 * first, out + 16 * first) == NULL)) {
		rc = -1;
	}
	return rc;
}

int
cv_aes_cbc(int decrypt, size_t key_len, const uint8_t *key, const uint8_t *iv, size_t len, const uint8_t *in, uint8_t *out)
{
	const struct ccmode_cbc *m = decrypt ? &mc_aes_cbc_decrypt : &mc_aes_cbc_encrypt;
	cccbc_ctx_decl(m->size, c);
	uint8_t chain[16];
	int rc = m->init(m, c, key_len, key);

	memcpy(chain, iv, 16);
	return rc ? rc : m->cbc(c, (cccbc_iv *)chain, len / 16, in, out);
}

/* in place, as the kernel's one caller has it */
int
cv_aes_cts(int decrypt, size_t key_len, const uint8_t *key, const uint8_t *iv, size_t len, const uint8_t *in, uint8_t *out)
{
	const struct ccmode_cbc *m = decrypt ? &mc_aes_cbc_decrypt : &mc_aes_cbc_encrypt;
	cccbc_ctx_decl(m->size, c);
	uint8_t chain[16];

	memcpy(chain, iv, 16);
	memcpy(out, in, len);
	return m->init(m, c, key_len, key) ||
	       (decrypt ? mc_cts3_decrypt : mc_cts3_encrypt)(m, c, (cccbc_iv *)chain, len, out, out) != len;
}

/* 0 for a right signature, 1 for a wrong one, 2 for a key that was refused */
int
cv_rsa(const char *digest, size_t digest_len, const uint8_t *value, size_t mod_len, const uint8_t *mod, size_t exp_len,
    const uint8_t *exp, size_t sig_len, const uint8_t *sig)
{
	const uint8_t *oid = strcmp(digest, "sha1") == 0 ? CC_DIGEST_OID_SHA1 : strcmp(digest, "sha256") == 0 ?
	    CC_DIGEST_OID_SHA256 : strcmp(digest, "sha384") == 0 ? CC_DIGEST_OID_SHA384 : CC_DIGEST_OID_SHA512;
	ccrsa_pub_ctx_decl_nbits(4096, key);
	bool valid;

	ccrsa_ctx_n(key) = ccn_nof(4096);
	if (mc_rsa_make_pub(key, exp_len, exp, mod_len, mod) != 0) {
		return 2;
	}
	return mc_rsa_verify_pkcs1v15(key, oid, digest_len, value, sig_len, sig, &valid) != 0 || !valid;
}

int
cv_hmac(const char *digest, size_t key_len, const uint8_t *key, size_t len, const uint8_t *in, uint8_t *out)
{
	static const struct {
		const char *name;
		const struct ccdigest_info *di;
	} digests[] = {
		{ "md5", &mc_md5_di }, { "sha1", &mc_sha1_di }, { "sha256", &mc_sha256_di }, { "sha384", &mc_sha384_di },
		{ "sha512", &mc_sha512_di },
	};

	for (size_t i = 0; i < sizeof(digests) / sizeof(digests[0]); i++) {
		if (strcmp(digests[i].name, digest) == 0) {
			cchmac(digests[i].di, key_len, key, len, in, out);
			return 0;
		}
	}
	return -1;
}
