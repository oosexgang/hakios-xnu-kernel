/*
 * An item made in the memory the SoC's processors share (bsd/dev/board/soc/smem.h reads what is there). The memory is everybody's:
 * a wrong word here is a wrong word for the modem, the audio DSP, TrustZone. So it is written in one way only, as Linux's
 * qcom_smem_alloc_private() does it, under the hardware lock all processors take:
 *
 *   - the partition is walked as it is now, and left alone unless its entries end exactly at its mark;
 *   - the entry, its item in zeroes, then a barrier, and last the mark, in one store: nobody sees half of either;
 *   - an item that is there is never made again.
 *
 * The lock is a word of the TCSR's mutex block (dt: qcom,tcsr-mutex; qcom_hwspinlock.c): it takes the number of whoever
 * writes it while it holds zero, and keeps it until zero is written. The application processor's number is 1, for all
 * its cores: two of our drivers do not keep each other out with it, so a caller holds darwin_smem_alloc_lock as well
 * (bsd/dev/board/soc/soc.c). The file that includes this one has rd() and wr() (board/mmio.h).
 */
#ifndef DARWIN_SMEM_ALLOC_H
#define DARWIN_SMEM_ALLOC_H

#include "smem.h"
#include "cache.h"
#include "time.h"

#define SMEM_LOCK_US            1u
#define SMEM_LOCK_WAIT_MS       1000            /* as Linux waits; a lock that somebody keeps is said, not waited for */

#define SMEM_SAYS_LOCKED        "THE SHARED MEMORY'S LOCK IS HELD BY ANOTHER PROCESSOR and stays so for a second"
#define SMEM_SAYS_MARKS         "the partition's marks make no sense"
#define SMEM_SAYS_ENTRIES       "the partition's entries do not end at its mark, or the item has appeared"
#define SMEM_SAYS_FULL          "the partition has no room for it"
#define SMEM_SAYS_SIZE          "not a size for an item"

/* (the area is mapped, and what is written lies inside it: checked by darwin_smem_make_locked()) */
static inline void
darwin_smem_write(const struct darwin_smem *area, uint32_t offset, uint32_t value)
{
	wr((vm_offset_t)area->at + offset, value);
}

static inline const char *
darwin_smem_make_locked(const struct darwin_smem *area, uint32_t partition, uint16_t item, uint32_t bytes)
{
	const uint32_t item_size = (bytes + 7) & ~7u;
	struct smem_partition header;
	struct smem_entry entry;
	uint32_t at, after;

	if (bytes == 0 || bytes > area->size) {
		return SMEM_SAYS_SIZE;
	}
	if (partition == 0 || (partition & 3) || !darwin_smem_peek(area, partition, &header, sizeof(header)) ||
	    memcmp(header.magic, "$PRT", 4) != 0 || header.size > area->size - partition || header.free_cached > header.size ||
	    header.free_uncached > header.free_cached || (header.free_uncached & 3)) {
		return SMEM_SAYS_MARKS;
	}
	for (at = sizeof(header); at < header.free_uncached;) {
		if (!darwin_smem_peek(area, partition + at, &entry, sizeof(entry)) || entry.canary != SMEM_CANARY ||
		    entry.item == item || entry.size > header.size) {
			break;
		}
		at += (uint32_t)sizeof(entry) + entry.padding_header + entry.size;
	}
	if (at != header.free_uncached) {
		return SMEM_SAYS_ENTRIES;
	}
	if (sizeof(entry) + item_size > header.free_cached - at) {
		return SMEM_SAYS_FULL;
	}
	after = at + (uint32_t)sizeof(entry) + item_size;
	darwin_smem_write(area, partition + at, SMEM_CANARY | (uint32_t)item << 16);
	darwin_smem_write(area, partition + at + 4, item_size);
	darwin_smem_write(area, partition + at + 8, item_size - bytes);         /* the padding behind the item; none in front */
	darwin_smem_write(area, partition + at + 12, 0);
	for (uint32_t i = at + (uint32_t)sizeof(entry); i < after; i += 4) {
		darwin_smem_write(area, partition + i, 0);
	}
	darwin_barrier();
	darwin_smem_write(area, partition + __offsetof(struct smem_partition, free_uncached), after);
	darwin_barrier();
	return NULL;
}

/*
 * An item of that number and size made in the partition at `partition' (darwin_smem_partition()), in zeroes. NULL: made;
 * else why not, and nothing has been written. `lock' is the mutex's word, mapped; *holder says who had it to the last.
 */
static inline const char *
darwin_smem_make(const struct darwin_smem *area, vm_offset_t lock, uint32_t partition, uint16_t item, uint32_t bytes, uint32_t *holder)
{
	const char *problem = SMEM_SAYS_LOCKED;

	for (uint32_t ms = 0; ms <= SMEM_LOCK_WAIT_MS; ms++) {
		wr(lock, SMEM_LOCK_US);
		*holder = rd(lock);
		if (*holder == SMEM_LOCK_US) {
			problem = darwin_smem_make_locked(area, partition, item, bytes);
			darwin_barrier();               /* (all of it written before another may come in) */
			wr(lock, 0);
			break;
		}
		sleep_ms(1);
	}
	return problem;
}

#endif /* DARWIN_SMEM_ALLOC_H */
