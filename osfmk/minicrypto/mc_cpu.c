/*
 * minicrypto: which cryptographic instructions this processor has (mc_cpu.h).
 *
 * The cores of a big.LITTLE phone answer alike here: the architecture lets them differ, no phone's do, and Linux refuses
 * to start a core that does. A Raspberry Pi's Cortex-A53 and A72 have none of them.
 */
#include <stdint.h>

#include "mc_cpu.h"

struct mc_cpu mc_cpu;

/* ID_AA64ISAR0_EL1 (Arm ARM D24.2.83): AES [7:4], 1 AES and 2 AES and PMULL; SHA1 [11:8]; SHA2 [15:12], 1 SHA-256 and 2
 * SHA-512 too. Fields count up: a later value has what an earlier one has. */
#define ISAR0_AES(v)            (((v) >> 4) & 0xf)
#define ISAR0_SHA1(v)           (((v) >> 8) & 0xf)
#define ISAR0_SHA2(v)           (((v) >> 12) & 0xf)

void
mc_cpu_init(void)
{
#if MC_ARM64
	uint64_t isar0;

	/* (readable only at EL1: the host tests leave this file out and set mc_cpu themselves) */
	__asm__ volatile ("mrs %0, ID_AA64ISAR0_EL1" : "=r" (isar0));
	mc_cpu.aes = ISAR0_AES(isar0) >= 1;
	mc_cpu.pmull = ISAR0_AES(isar0) >= 2;
	mc_cpu.sha1 = ISAR0_SHA1(isar0) >= 1;
	mc_cpu.sha256 = ISAR0_SHA2(isar0) >= 1;
	mc_cpu.sha512 = ISAR0_SHA2(isar0) >= 2;
#endif
}
