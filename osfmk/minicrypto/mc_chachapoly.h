/*
 * minicrypto: ChaCha20-Poly1305 (mc_chachapoly.c): the calls of the kernel's struct ccchacha20poly1305_fns.
 */
#ifndef _MC_CHACHAPOLY_H_
#define _MC_CHACHAPOLY_H_

#include <corecrypto/ccchacha20poly1305.h>
#include <stddef.h>
#include <stdint.h>

/* (`info' is not looked at: there is one implementation) */
int mc_ccp_init(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, const uint8_t *key);
int mc_ccp_reset(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx);
int mc_ccp_setnonce(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, const uint8_t *nonce);
int mc_ccp_incnonce(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, uint8_t *nonce);
int mc_ccp_aad(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, size_t nbytes, const void *aad);
int mc_ccp_encrypt(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, size_t nbytes, const void *in,
    void *out);
int mc_ccp_decrypt(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, size_t nbytes, const void *in,
    void *out);
int mc_ccp_finalize(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, uint8_t *tag);
int mc_ccp_verify(const struct ccchacha20poly1305_info *info, ccchacha20poly1305_ctx *ctx, const uint8_t *tag);

const char *mc_chachapoly_selftest(void);

#endif /* _MC_CHACHAPOLY_H_ */
