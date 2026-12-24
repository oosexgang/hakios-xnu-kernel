/*
 * Darwin GSI: the processors' ID registers, for a Linux that does not answer a process's MRS of them.
 *
 * The kernel reads what the processors have from ID_AA64ISAR0_EL1 and the rest (commpage.c: what it tells the
 * system's code, hw.optional.*). Linux answers those reads at EL0 from 4.11 on (HWCAP_CPUID); before, each is an
 * undefined instruction -- and the phones with ARMv8.0 cores (the Snapdragon 625 to 835) mostly have Linux 4.4.
 * There the kernel's SIGILL is answered with this: each register made of what AT_HWCAP says, field by field, as
 * Linux 4.11 and later make AT_HWCAP of the registers (arch/arm64/kernel/cpufeature.c, arm64_elf_hwcaps). A field
 * AT_HWCAP says nothing of is 0 (nothing), but FP and AdvSIMD, where 0 is "there" and 0xf "not". MIDR_EL1, MPIDR_EL1
 * and REVIDR_EL1 as Linux 4.11 and later answer them (emulate_id_reg()): the processor's own MIDR (which the launcher
 * reads from Linux's sysfs or /proc/cpuinfo: gsi_boot's midr), bit 31 alone, 0. The registers not here are 0.
 *
 * gsi_idreg_mrs(insn, hwcap, midr, &value): whether insn is an MRS of op0 3, op1 0, CRn 0 (MIDR_EL1, the ID
 * registers); if so, value is what it reads.
 */
#ifndef GSI_IDREGS_H
#define GSI_IDREGS_H

#include <stdbool.h>
#include <stdint.h>

/* Linux's AT_HWCAP (arch/arm64/include/uapi/asm/hwcap.h) */
#define GSI_HWCAP_FP            (1ull << 0)
#define GSI_HWCAP_ASIMD         (1ull << 1)
#define GSI_HWCAP_AES           (1ull << 3)
#define GSI_HWCAP_PMULL         (1ull << 4)
#define GSI_HWCAP_SHA1          (1ull << 5)
#define GSI_HWCAP_SHA2          (1ull << 6)
#define GSI_HWCAP_CRC32         (1ull << 7)
#define GSI_HWCAP_ATOMICS_BIT   (1ull << 8)
#define GSI_HWCAP_FPHP          (1ull << 9)
#define GSI_HWCAP_ASIMDHP       (1ull << 10)
#define GSI_HWCAP_CPUID         (1ull << 11)
#define GSI_HWCAP_ASIMDRDM      (1ull << 12)
#define GSI_HWCAP_JSCVT         (1ull << 13)
#define GSI_HWCAP_FCMA          (1ull << 14)
#define GSI_HWCAP_LRCPC         (1ull << 15)
#define GSI_HWCAP_DCPOP         (1ull << 16)
#define GSI_HWCAP_SHA3          (1ull << 17)
#define GSI_HWCAP_SM3           (1ull << 18)
#define GSI_HWCAP_SM4           (1ull << 19)
#define GSI_HWCAP_ASIMDDP       (1ull << 20)
#define GSI_HWCAP_SHA512        (1ull << 21)
#define GSI_HWCAP_SVE           (1ull << 22)
#define GSI_HWCAP_ASIMDFHM      (1ull << 23)
#define GSI_HWCAP_DIT           (1ull << 24)
#define GSI_HWCAP_USCAT         (1ull << 25)
#define GSI_HWCAP_ILRCPC        (1ull << 26)
#define GSI_HWCAP_FLAGM         (1ull << 27)
#define GSI_HWCAP_SSBS          (1ull << 28)
#define GSI_HWCAP_SB            (1ull << 29)
#define GSI_HWCAP_PACA          (1ull << 30)
#define GSI_HWCAP_PACG          (1ull << 31)

/* (the field at shift: v where the capability is there, else none) */
#define GSI_IDF(hwcap, cap, shift, v, none)     ((uint64_t)(((hwcap) & (cap)) ? (v) : (none)) << (shift))

static inline uint64_t
gsi_idreg_isar0(uint64_t h)
{
	return GSI_IDF(h, GSI_HWCAP_AES, 4, (h & GSI_HWCAP_PMULL) ? 2 : 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_SHA1, 8, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_SHA2, 12, (h & GSI_HWCAP_SHA512) ? 2 : 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_CRC32, 16, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_ATOMICS_BIT, 20, 2, 0) |
	       GSI_IDF(h, GSI_HWCAP_ASIMDRDM, 28, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_SHA3, 32, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_SM3, 36, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_SM4, 40, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_ASIMDDP, 44, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_ASIMDFHM, 48, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_FLAGM, 52, 1, 0);
}

static inline uint64_t
gsi_idreg_isar1(uint64_t h)
{
	return GSI_IDF(h, GSI_HWCAP_DCPOP, 0, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_PACA, 8, 1, 0) |   /* API: the implementation's algorithm */
	       GSI_IDF(h, GSI_HWCAP_JSCVT, 12, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_FCMA, 16, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_LRCPC, 20, (h & GSI_HWCAP_ILRCPC) ? 2 : 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_PACG, 28, 1, 0) |  /* GPI */
	       GSI_IDF(h, GSI_HWCAP_SB, 36, 1, 0);
}

static inline uint64_t
gsi_idreg_pfr0(uint64_t h)
{
	return 1ull << 0 | 1ull << 4 |                  /* EL0, EL1: AArch64 */
	       GSI_IDF(h, GSI_HWCAP_FP, 16, (h & GSI_HWCAP_FPHP) ? 1 : 0, 0xf) |
	       GSI_IDF(h, GSI_HWCAP_ASIMD, 20, (h & GSI_HWCAP_ASIMDHP) ? 1 : 0, 0xf) |
	       GSI_IDF(h, GSI_HWCAP_SVE, 32, 1, 0) |
	       GSI_IDF(h, GSI_HWCAP_DIT, 48, 1, 0);
}

static inline uint64_t
gsi_idreg_pfr1(uint64_t h)
{
	return GSI_IDF(h, GSI_HWCAP_SSBS, 4, 2, 0);
}

static inline uint64_t
gsi_idreg_mmfr2(uint64_t h)
{
	return GSI_IDF(h, GSI_HWCAP_USCAT, 32, 1, 0);
}

/* the register an MRS of S3_0_C0_<crm>_<op2> reads */
static inline uint64_t
gsi_idreg(unsigned crm, unsigned op2, uint64_t hwcap, uint64_t midr)
{
	switch (crm << 3 | op2) {
	case 0 << 3 | 0: return midr;                   /* MIDR_EL1 */
	case 0 << 3 | 5: return 1ull << 31;             /* MPIDR_EL1: Linux's SYS_MPIDR_SAFE_VAL */
	case 0 << 3 | 6: return 0;                      /* REVIDR_EL1 */
	case 4 << 3 | 0: return gsi_idreg_pfr0(hwcap);
	case 4 << 3 | 1: return gsi_idreg_pfr1(hwcap);
	case 6 << 3 | 0: return gsi_idreg_isar0(hwcap);
	case 6 << 3 | 1: return gsi_idreg_isar1(hwcap);
	case 7 << 3 | 2: return gsi_idreg_mmfr2(hwcap);
	default: return 0;
	}
}

static inline bool
gsi_idreg_mrs(uint32_t insn, uint64_t hwcap, uint64_t midr, uint64_t *value)
{
	/* MRS Xt, S3_0_C0_<CRm>_<op2>: 1101 0101 0011 1000 0000 CRm op2 Rt */
	if ((insn & 0xfffff000) != 0xd5380000) {
		return false;
	}
	*value = gsi_idreg((insn >> 8) & 15, (insn >> 5) & 7, hwcap, midr);
	return true;
}

#endif /* GSI_IDREGS_H */
