/*
 * Darwin GSI: the first processor's MIDR_EL1 as Linux says it to a process (launcher.c's host_midr(): gsi_boot's
 * midr, for a kernel whose MRS of it Linux does not answer, before 4.11). Linux's sysfs has it from 4.7 on
 * (/sys/devices/system/cpu/cpu0/regs/identification/midr_el1); /proc/cpuinfo has its fields on any arm64 Linux, the
 * first processor's first:
 *
 *	CPU implementer	: 0x41
 *	CPU architecture: 8
 *	CPU variant	: 0x0
 *	CPU part	: 0xd03
 *	CPU revision	: 4
 *
 * The architecture there is "8"; the register's field is 0xf (the ID registers say the rest).
 *
 * And whether any processor is a Cortex-A53 (ARM's part 0xd03, or Qualcomm's Kryo 2xx Silver, 0x801, which is one, as
 * Linux's errata lists have it): gsi_boot's errata (GSI_ERRATA_A53), for the kernel to keep the shared cache's code off
 * the A53's errata 843419 and 835769 (gsi/kernel/gsi_lse.h). Of each processor's sysfs register, else of each of
 * /proc/cpuinfo's processors.
 */
#ifndef GSI_HOST_MIDR_H
#define GSI_HOST_MIDR_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the register /proc/cpuinfo's text in f says of its first processor; 0 if it lacks one of the four fields */
static inline uint64_t
gsi_cpuinfo_midr(FILE *f)
{
	char line[256];
	long impl = -1, variant = -1, part = -1, rev = -1;

	while (fgets(line, sizeof(line), f) != NULL) {
		const char *colon = strchr(line, ':');
		long *field = strncmp(line, "CPU implementer", 15) == 0 ? &impl :
		    strncmp(line, "CPU variant", 11) == 0 ? &variant :
		    strncmp(line, "CPU part", 8) == 0 ? &part :
		    strncmp(line, "CPU revision", 12) == 0 ? &rev : NULL;
		if (field != NULL && colon != NULL && *field < 0) {
			char *end;
			const long v = strtol(colon + 1, &end, 0);
			if (end != colon + 1) {
				*field = v;
			}
		}
		if (impl >= 0 && variant >= 0 && part >= 0 && rev >= 0) {
			break;
		}
	}
	if (impl < 0 || variant < 0 || part < 0 || rev < 0) {
		return 0;
	}
	return (uint64_t)(impl & 0xff) << 24 | (uint64_t)(variant & 0xf) << 20 | 0xfull << 16 |
	       (uint64_t)(part & 0xfff) << 4 | (uint64_t)(rev & 0xf);
}

/* a MIDR_EL1 of a Cortex-A53, or of a core made of one */
static inline int
gsi_midr_a53(uint64_t midr)
{
	const unsigned impl = (unsigned)(midr >> 24) & 0xff, part = (unsigned)(midr >> 4) & 0xfff;

	return (impl == 0x41 && part == 0xd03) || (impl == 0x51 && part == 0x801);
}

/* whether any of the processors /proc/cpuinfo's text in f lists is one (its implementer and part, processor by processor) */
static inline int
gsi_cpuinfo_a53(FILE *f)
{
	char line[256];
	long impl = -1, part = -1;

	while (fgets(line, sizeof(line), f) != NULL) {
		const char *colon = strchr(line, ':');
		if (strncmp(line, "processor", 9) == 0) {
			impl = part = -1;
		}
		long *field = strncmp(line, "CPU implementer", 15) == 0 ? &impl : strncmp(line, "CPU part", 8) == 0 ? &part : NULL;
		if (field != NULL && colon != NULL) {
			char *end;
			const long v = strtol(colon + 1, &end, 0);
			if (end != colon + 1) {
				*field = v;
			}
		}
		if (impl >= 0 && part >= 0 && gsi_midr_a53((uint64_t)(impl & 0xff) << 24 | (uint64_t)(part & 0xfff) << 4)) {
			return 1;
		}
	}
	return 0;
}

#endif /* GSI_HOST_MIDR_H */
