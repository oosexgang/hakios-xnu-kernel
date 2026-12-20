/*
 * minicrypto: which of the processor's cryptographic instructions the ciphers and digests may use.
 *
 * Every algorithm here has a portable form that is always right; an instruction is a faster way to the same bytes. Both
 * give the same answer for the same context, so what is set here may change between two calls (the tests run each form).
 */
#ifndef _MC_CPU_H_
#define _MC_CPU_H_

#include <stdbool.h>

struct mc_cpu {
	bool aes;               /* FEAT_AES: AESE, AESD, AESMC, AESIMC */
	bool pmull;             /* FEAT_PMULL: the 64-bit polynomial multiplication (GHASH) */
	bool sha1;              /* FEAT_SHA1 */
	bool sha256;            /* FEAT_SHA256 */
	bool sha512;            /* FEAT_SHA512 */
};

extern struct mc_cpu mc_cpu;

/* What this processor has, from ID_AA64ISAR0_EL1. Once, before anything else here is used; without it nothing is. */
void mc_cpu_init(void);

/* The instructions are compiled in by function, not for the whole kernel: these mark such a function. */
#if defined(MC_PLAIN_C)
#define MC_ARM64        0       /* (the tests: the forms for a machine that is not arm64, on one that is) */
#elif defined(__aarch64__) && defined(__clang__)
#define MC_ARM64        1
#define MC_TARGET_AES   __attribute__((target("aes")))
#define MC_TARGET_SHA2  __attribute__((target("sha2")))
#define MC_TARGET_SHA3  __attribute__((target("sha3")))
#elif defined(__aarch64__)
#define MC_ARM64        1
#define MC_TARGET_AES   __attribute__((target("+crypto")))
#define MC_TARGET_SHA2  __attribute__((target("+crypto")))
#define MC_TARGET_SHA3  __attribute__((target("arch=armv8.2-a+sha3")))
#else
#define MC_ARM64        0
#endif

#endif /* _MC_CPU_H_ */
