/*
 * An address space of a device's own, behind the SoC's SMMU (an Arm MMU-500, registers in bsd/dev/board/soc/smmu.h): page tables of
 * ours, one of the SMMU's translation contexts, and the match registers that send the device's streams through it. Once, for
 * the drivers of the devices that stand behind it: the radio, the IPA, the audio DSP (its sound and its sensors' domain) and
 * the camera. (The GPU has an SMMU of its own with other rules: bsd/dev/board/gpu/adreno_memory.c.)
 *
 * The boot chain leaves contexts and match registers in use, and more than one driver takes free ones: which are free is
 * looked up each time, under darwin_smmu_lock (bsd/dev/board/soc/soc.c). EVERY CALL HERE IS MADE WITH THAT LOCK HELD, from looking to
 * having taken; on the way back to the loader, when one core is left, without it.
 *
 *   1. the driver fills in .who, .say and .stream[]
 *   2. darwin_smmu_map*()     what the device is to see, at which addresses (more may follow while it is on)
 *   3. darwin_smmu_find()     a free context and a free match register for each stream; nothing is written
 *   4. darwin_smmu_on()       the context gets our tables, the streams go through it; on failure all is put back
 *   5. darwin_smmu_faults()   what the SMMU has refused the device
 *   6. darwin_smmu_off()      everything as it was found; the next darwin_smmu_find() looks afresh
 *
 * Addresses have 39 bits, pages 4 KB. Where an address and what is behind it are both aligned and the piece is large enough,
 * a block of 2 MB or 1 GB is used.
 */
#ifndef DARWIN_SMMU_SPACE_H
#define DARWIN_SMMU_SPACE_H

#include <kern/locks.h>
#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>
#include "smmu.h"

/* (bsd/dev/board/soc/soc.c) */
extern lck_mtx_t darwin_smmu_lock;

#define SMMU_SPACE_STREAMS      2u
#define SMMU_SPACE_TABLES       128u            /* the most tables of 4 KB a space has */

/*
 * How memory is seen by the device: a descriptor's attributes, to which its kind and its address are added. Both are Linux's
 * for a device: for requests of either privilege, shared outside the cores' cluster, accessed, not global; the first not
 * cached, the second a device's registers (its IOMMU_MMIO), never executed.
 */
#define SMMU_MEMORY             (1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)
#define SMMU_REGISTERS          (SMMU_MEMORY | 2ull << 2 | 1ull << 53 | 1ull << 54)

/* The streams a device comes in on: the number and, in the mask, the bits of it that are not looked at (a device tree's "iommus"). */
struct darwin_smmu_stream {
	uint32_t id, mask;
};

struct darwin_smmu_space {
	/* the driver's */
	const char *who;                        /* what its lines begin with */
	int (*say)(const char *format, ...) __printflike(1, 2);
	int (*loud)(const char *format, ...) __printflike(1, 2);        /* for what has gone wrong; NULL: say */
	struct darwin_smmu_stream stream[SMMU_SPACE_STREAMS];
	unsigned streams;
	bool take_over;                         /* a match register set just as ours would be was left by a kernel before: taken */
	bool pass_will_do;                      /* a stream the boot chain lets through untranslated is left so (.passed) */

	/* bsd/dev/board/soc/smmu_space.c's */
	bool found, on, passed, left_over, unmatched_said;
	uint32_t context, old_sctlr;
	struct {
		uint32_t match, old_smr, old_s2cr;
	} taken[SMMU_SPACE_STREAMS];
	vm_offset_t global, second, bank;       /* the registers: the SMMU's, its second page, our context's */
	struct {
		uint64_t *at, physical;
	} tables[SMMU_SPACE_TABLES];            /* the root is the first; the memory is kept when the space is off */
	unsigned table_count, tables_made;      /* in use; and there is memory for */
};

extern bool darwin_smmu_map(struct darwin_smmu_space *space, uint64_t address, uint64_t physical, uint64_t size, uint64_t attributes);
/* kernel memory, which need not be in one piece physically; whole pages */
extern bool darwin_smmu_map_kernel(struct darwin_smmu_space *space, uint64_t address, vm_offset_t memory, uint64_t size, uint64_t attributes);
extern void darwin_smmu_unmap_all(struct darwin_smmu_space *space);             /* (only while it is off) */

extern bool darwin_smmu_find(struct darwin_smmu_space *space);
extern bool darwin_smmu_on(struct darwin_smmu_space *space);
extern bool darwin_smmu_faults(struct darwin_smmu_space *space, const char *when);      /* true: there were some; they are cleared */
extern void darwin_smmu_refuse(struct darwin_smmu_space *space);                /* the streams to fault from here on; still on */
extern void darwin_smmu_off(struct darwin_smmu_space *space);

/*
 * The SMMU as it is now, in words, for a driver's first steps: on or off, what it does with a stream nobody matches, how much of it is
 * free, and which match registers cover one of the COUNT streams. Only reads. Returns how many do; -1: the SoC file does not say where
 * the SMMU is.
 */
extern int darwin_smmu_show(const char *who, int (*say)(const char *format, ...) __printflike(1, 2), const struct darwin_smmu_stream *streams,
    unsigned count);

#endif /* DARWIN_SMMU_SPACE_H */
