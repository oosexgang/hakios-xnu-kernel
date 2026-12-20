/*
 * minicrypto: the compression functions of SHA-1, SHA-256 and SHA-512 in the processor's instructions (mc_sha_arm.c).
 *
 * Each takes whole blocks into the state, as the portable ones in mc_digests.c do, whose constants they share. To be called
 * only where mc_cpu says the processor has them; on another architecture there are none and MC_ARM64 is 0.
 */
#ifndef _MC_SHA_H_
#define _MC_SHA_H_

#include <stddef.h>
#include <stdint.h>

#include "mc_cpu.h"

#if MC_ARM64
void mc_sha1_arm(uint32_t state[5], const uint8_t *in, size_t nblocks);
void mc_sha256_arm(uint32_t state[8], const uint8_t *in, size_t nblocks);
void mc_sha512_arm(uint64_t state[8], const uint8_t *in, size_t nblocks);
#endif

extern const uint64_t mc_sha512_k[80];
extern const uint32_t ccsha256_K[64];   /* the kernel's built-in corecrypto's (osfmk/corecrypto/ccsha256_K.c) */

#endif /* _MC_SHA_H_ */
