/*
 * Darwin GSI: the kernel as a Linux process (Documentation/gsi-internals.md). There is no machine below it: no
 * interrupt controller, timer, page tables or caches of its own. Each of these is the host's (osfmk/gsi/).
 */

#ifndef _PEXPERT_ARM64_GSI_H
#define _PEXPERT_ARM64_GSI_H

#define DARWIN_GSI 1
#define NO_MONITOR 1
#define NO_ECORE 1

#define __ARM_ARCH__              8
#define __ARM_VMSA__              8
#define __ARM_VFP__               4
#define __ARM_COHERENT_CACHE__    1
#define __ARM_DEBUG__             7
/* (4 KB pages, as the BCM2837 configuration every phone of Darwin runs: the host's page on most phones) */

/* (as BCM2837.h: apple_arm64_cpu.h reads the core type from MPIDR, which a host core does not have) */
#define MPIDR_CORETYPE_SHIFT  (16)
#define MPIDR_CORETYPE_WIDTH  (3)
#define MPIDR_CORETYPE_MASK   ((1ULL << MPIDR_CORETYPE_WIDTH) - 1)
#define MPIDR_CORETYPE_ACC_E  (0ULL)
#define MPIDR_CORETYPE_ACC_P  (1ULL)
#define MPIDR_CORETYPE_ACC_M  (4ULL)

#endif /* ! _PEXPERT_ARM64_GSI_H */
