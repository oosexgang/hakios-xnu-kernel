/*
 * minicrypto: a minimal stand-in for Apple's corecrypto kext, enough for the
 * open-source kernel to boot without it. See mc_provider.c.
 */
#ifndef _MINICRYPTO_H_
#define _MINICRYPTO_H_

#include <corecrypto/ccdigest.h>
#include <corecrypto/ccmode_impl.h>      /* ccgcm_ctx */

extern const struct ccdigest_info mc_md5_di;
extern const struct ccdigest_info mc_sha1_di;
extern const struct ccdigest_info mc_sha256_di;
extern const struct ccdigest_info mc_sha384_di;
extern const struct ccdigest_info mc_sha512_di;

void mc_digest(const struct ccdigest_info *di, size_t len, const void *data, void *digest);
const char *mc_digest_selftest(void);

/* AES (mc_aes.c) */
struct ccmode_ecb;
struct ccmode_cbc;
struct ccmode_ctr;
extern const struct ccmode_ecb mc_aes_ecb_encrypt, mc_aes_ecb_decrypt;
extern const struct ccmode_cbc mc_aes_cbc_encrypt, mc_aes_cbc_decrypt;
extern const struct ccmode_ctr mc_aes_ctr_crypt;
const char *mc_aes_selftest(void);

/* AES-XTS (mc_aes_xts.c) */
extern const struct ccmode_xts mc_aes_xts_encrypt, mc_aes_xts_decrypt;
const char *mc_aes_xts_selftest(void);

/* AES-GCM (mc_aes_gcm.c); the two calls are struct crypto_functions' ccgcm_init_with_iv_fn and ccgcm_inc_iv_fn */
extern const struct ccmode_gcm mc_aes_gcm_encrypt, mc_aes_gcm_decrypt;
int mc_aes_gcm_init_with_iv(const struct ccmode_gcm *mode, ccgcm_ctx *ctx, size_t key_nbytes, const void *key, const void *iv);
int mc_aes_gcm_inc_iv(const struct ccmode_gcm *mode, ccgcm_ctx *ctx, void *iv);
const char *mc_aes_gcm_selftest(void);

/* ChaCha20's block function (RFC 8439 2.3): blocks of 64 bytes from counter on, into out */
void mc_chacha20_blocks(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t *out, size_t blocks);
const char *mc_chacha_selftest(void);

#endif /* _MINICRYPTO_H_ */
