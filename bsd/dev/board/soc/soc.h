/*
 * What the drivers of one Qualcomm SoC share while each starts its own part beside the others: the memory its processors have
 * in common (bsd/dev/board/soc/smem.h), the mailbox to the always-on processor (bsd/dev/board/soc/aop_mailbox.h), the boot loader's list of what
 * RPMh can switch (bsd/dev/board/soc/cmd_db.h), and the locks around each. Where they are is in the SoC file: ipc { }, rpmh { }.
 *
 * Each is mapped by whoever asks first, and once for all.
 */
#ifndef DARWIN_BOARD_SOC_H
#define DARWIN_BOARD_SOC_H

#include "smem.h"

struct cmd_db_header;

/*
 * The memory the processors share, for bsd/dev/board/soc/smem.h's readers; its `at' is NULL when it cannot be mapped (they find nothing
 * then).
 */
struct darwin_smem darwin_soc_smem(void);

/*
 * An item made in the partition at `partition' (darwin_smem_partition()), in zeroes, under the hardware's lock and ours. NULL: made;
 * else why not, nothing is written, and *holder says which processor had the lock to the last.
 */
const char *darwin_soc_smem_make(uint32_t partition, uint32_t item, uint32_t bytes, uint32_t *holder);

/* The mailbox to the always-on processor opened, unless it is. NULL: it is open, and *was_open says whether it was; else what went wrong. */
const char *darwin_soc_aop_open(bool *was_open);

/*
 * A message to the always-on processor, the mailbox opened first if nobody has. NULL: it has been taken; else what went wrong. On
 * the way back to the loader (`leaving') the other cores are stopped, so no lock is taken and nothing is opened any more.
 */
const char *darwin_soc_aop_send(const char *text, bool leaving);

/*
 * The list of what RPMh can switch, for bsd/dev/board/soc/cmd_db.h's readers; NULL: the boot loader has left none, or one nobody here can
 * read.
 */
const struct cmd_db_header *darwin_soc_cmd_db(void);

/*
 * A supply rail asked for by level: the position in its list of levels that RPMh is to be told, the first at or above `level', and
 * in *address for what. -1: there is no such rail (*address is 0) or none of its levels is as high.
 */
int darwin_soc_rail(const char *name, uint32_t level, uint32_t *address);

/*
 * A request to RPMh for `count' of its resources at once, each a value for an address out of the list, and its answer waited for.
 * NULL: it has been done; else what went wrong. No lock is taken when `leaving'.
 */
const char *darwin_soc_rpmh_ask(const uint32_t *addresses, const uint32_t *values, unsigned count, bool leaving);

/*
 * Whether a request with that outcome may be in force: it was done, or it was sent and not answered. What was asked for is then to be
 * given back; a request that was never sent is not.
 */
bool darwin_soc_rpmh_sent(const char *problem);

/* Where a resource of that name is in RPMh; 0: it has none, or there is no list. */
uint32_t darwin_soc_rpmh_address(const char *name);

/*
 * A regulator on at so many millivolts, by its name in the list ("ldoc2"); an LDO in its high power mode. NULL: RPMh has done it; else
 * what went wrong. *voted is its address from the moment the request is sent, for darwin_soc_regulator_off(): one that was not
 * answered may be in force all the same.
 */
const char *darwin_soc_regulator_on(const char *name, uint32_t millivolts, uint32_t *voted);

/*
 * That vote withdrawn, if there is one: the enable alone, another may want the regulator on. NULL: done, or nothing to do, and *voted
 * is 0; else what went wrong, and it can be asked again.
 */
const char *darwin_soc_regulator_off(uint32_t *voted, bool leaving);

/* The readers of bsd/dev/board/soc/smem.h on the one area there is. */
static inline bool __attribute__((unused))
darwin_soc_smem_peek(uint64_t offset, void *to, uint32_t size)
{
	const struct darwin_smem area = darwin_soc_smem();

	return darwin_smem_peek(&area, offset, to, size);
}

static inline uint32_t __attribute__((unused))
darwin_soc_smem_partition(uint16_t one, uint16_t other, uint32_t *cacheline, uint32_t *size)
{
	const struct darwin_smem area = darwin_soc_smem();

	return darwin_smem_partition(&area, one, other, cacheline, size);
}

static inline unsigned __attribute__((unused))
darwin_soc_smem_items(uint32_t partition, uint32_t cacheline, struct smem_item *found, unsigned max)
{
	const struct darwin_smem area = darwin_soc_smem();

	return darwin_smem_items(&area, partition, cacheline, found, max);
}

#endif /* DARWIN_BOARD_SOC_H */
