/*
 * What the drivers of one Qualcomm SoC share (bsd/dev/board/soc/soc.h), and the locks around it:
 *
 *   darwin_aop_mailbox_lock   the mailbox to the always-on processor: one message at a time
 *   darwin_smem_alloc_lock    items made in the shared memory: its hardware lock is taken under one number by all of our drivers, so it
 *                             does not keep two of them apart
 *   darwin_rsc_lock           RPMh's sequencer (slot set 0 of the RSC): one lock for all who ask RPMh for something, the touch's, the
 *                             radio's, the memory's, the modem's; two locks let two of them write one slot at once
 *   darwin_smmu_lock          a free match register and context of the SMMU, found and taken (bsd/dev/board/soc/smmu_space.c)
 */
#include <kern/locks.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <sys/systm.h>
#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "smem_alloc.h"
#include "cmd_db.h"
#include "time.h"

/*
 * On the way back to the loader the other cores are stopped and nobody would wake a thread that sleeps: from then on these headers'
 * waits burn the time. There is no way back from there, so the first to say so says it for all.
 */
static bool soc_leaving;

static void
soc_wait_us(uint32_t us)
{
	if (soc_leaving) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}

#define sleep_us soc_wait_us
#include "aop_mailbox.h"
#include "rpmh.h"
#undef sleep_us
#include "soc.h"

static LCK_GRP_DECLARE(darwin_soc_lock_group, "darwin-soc");

static LCK_MTX_DECLARE(darwin_aop_mailbox_lock, &darwin_soc_lock_group);
static LCK_MTX_DECLARE(darwin_smem_alloc_lock, &darwin_soc_lock_group);
static LCK_MTX_DECLARE(darwin_rsc_lock, &darwin_soc_lock_group);
LCK_MTX_DECLARE(darwin_smmu_lock, &darwin_soc_lock_group);

void darwin_rpmh_lock(void) { lck_mtx_lock(&darwin_rsc_lock); }
void darwin_rpmh_unlock(void) { lck_mtx_unlock(&darwin_rsc_lock); }

#define SOC_SAYS_UNSAID         "the SoC file does not say where its processors meet (ipc { })"

/*
 * Memory of the boot chain's, mapped once. It is memory and not registers: uncached, so that what other processors write is seen,
 * with no rules of alignment; and from the kernel's own map, as where ml_io_map() puts things there are 8 MB in all. Two who ask at
 * the same moment map it twice, and one of the mappings is used by all.
 */
static const volatile uint8_t *
soc_memory(const volatile uint8_t **mapped, uint32_t physical, uint32_t size)
{
	if (*mapped == NULL && physical != 0 && size != 0) {
		*mapped = (const volatile uint8_t *)ml_io_map_unmappable(physical, size, VM_WIMG_WCOMB);
	}
	return *mapped;
}

/* ---- the shared memory -------------------------------------------------------------------------------- */

struct darwin_smem
darwin_soc_smem(void)
{
	static const volatile uint8_t *mapped;
	const struct darwin_board *board = darwin_board();

	return (struct darwin_smem){ soc_memory(&mapped, board->ipc.smem, board->ipc.smem_size), mapped != NULL ? board->ipc.smem_size : 0 };
}

const char *
darwin_soc_smem_make(uint32_t partition, uint32_t item, uint32_t bytes, uint32_t *holder)
{
	static vm_offset_t hardware_lock;
	const struct darwin_smem area = darwin_soc_smem();
	const char *problem = SOC_SAYS_UNSAID;

	*holder = 0;
	lck_mtx_lock(&darwin_smem_alloc_lock);
	if (hardware_lock == 0 && darwin_board()->ipc.smem_lock != 0) {
		hardware_lock = ml_io_map(darwin_board()->ipc.smem_lock, 0x1000);
	}
	if (hardware_lock != 0 && area.at != NULL) {
		problem = darwin_smem_make(&area, hardware_lock, partition, (uint16_t)item, bytes, holder);
	}
	lck_mtx_unlock(&darwin_smem_alloc_lock);
	return problem;
}

/* ---- the always-on processor --------------------------------------------------------------------------- */

static struct aop_mailbox soc_mailbox = { .size = 0x400 };      /* (its box: 0 until it is open) */

/* With darwin_aop_mailbox_lock held. */
static const char *
soc_mailbox_open(bool *was_open)
{
	const struct darwin_board *board = darwin_board();

	*was_open = false;
	if (board->ipc.aoss == 0 || board->ipc.ipcc == 0) {
		return SOC_SAYS_UNSAID;
	}
	if (soc_mailbox.at == 0) {
		soc_mailbox.at = ml_io_map(board->ipc.aoss, soc_mailbox.size);
		soc_mailbox.doorbells = ml_io_map(board->ipc.ipcc, 0x1000);
	}
	return aop_open(&soc_mailbox, was_open);
}

const char *
darwin_soc_aop_open(bool *was_open)
{
	const char *problem;

	lck_mtx_lock(&darwin_aop_mailbox_lock);
	problem = soc_mailbox_open(was_open);
	lck_mtx_unlock(&darwin_aop_mailbox_lock);
	return problem;
}

const char *
darwin_soc_aop_send(const char *text, bool leaving)
{
	const char *problem = NULL;
	bool was_open;

	if (leaving) {
		soc_leaving = true;
		return aop_send(&soc_mailbox, text);    /* (which says so if it is not open) */
	}
	lck_mtx_lock(&darwin_aop_mailbox_lock);
	if (soc_mailbox.box == 0) {
		problem = soc_mailbox_open(&was_open);
	}
	if (problem == NULL) {
		problem = aop_send(&soc_mailbox, text);
	}
	lck_mtx_unlock(&darwin_aop_mailbox_lock);
	return problem;
}

/* ---- what RPMh can switch ------------------------------------------------------------------------------ */

const struct cmd_db_header *
darwin_soc_cmd_db(void)
{
	static const volatile uint8_t *mapped;
	const struct cmd_db_header *db = (const struct cmd_db_header *)(uintptr_t)
	    soc_memory(&mapped, darwin_board()->rpmh.cmd_db, darwin_board()->rpmh.cmd_db_size);

	return darwin_cmd_db_valid(db) ? db : NULL;
}

int
darwin_soc_rail(const char *name, uint32_t level, uint32_t *address)
{
	uint16_t levels[16];
	unsigned count = 0;

	*address = darwin_cmd_db_levels(darwin_soc_cmd_db(), darwin_board()->rpmh.cmd_db_size, name, levels, 16, &count);
	for (unsigned l = 0; *address != 0 && l < count; l++) {
		if (levels[l] >= level) {
			return (int)l;
		}
	}
	return -1;
}

#define SOC_SAYS_NO_RPMH        "the SoC file does not say where RPMh's sequencer is (rpmh { })"

const char *
darwin_soc_rpmh_ask(const uint32_t *addresses, const uint32_t *values, unsigned count, bool leaving)
{
	static vm_offset_t sequencer;

	soc_leaving |= leaving;
	if (sequencer == 0 && darwin_board()->rpmh.rsc != 0) {
		sequencer = ml_io_map(darwin_board()->rpmh.rsc, 0x10000);
	}
	return sequencer == 0 ? SOC_SAYS_NO_RPMH :
	       darwin_rpmh_send_shared(sequencer, darwin_board()->rpmh.tcs_offset, addresses, values, count, leaving);
}

bool
darwin_soc_rpmh_sent(const char *problem)
{
	return problem == NULL || strcmp(problem, RPMH_SAYS_NO_ANSWER) == 0;    /* (the words, not where they are) */
}

uint32_t
darwin_soc_rpmh_address(const char *name)
{
	return darwin_cmd_db_address(darwin_soc_cmd_db(), darwin_board()->rpmh.cmd_db_size, name);
}

/* ---- a regulator of RPMh's ("VRM"): its registers, from its address (Linux qcom-rpmh-regulator.c) --------- */

#define VRM_VOLTAGE             0x0             /* millivolts */
#define VRM_ENABLE              0x4
#define VRM_MODE                0x8
#define VRM_MODE_LDO_HPM        7               /* a switching regulator's modes are others, and stay as they are */

#define SOC_SAYS_NO_REGULATOR   "RPMh has no regulator of that name"

const char *
darwin_soc_regulator_on(const char *name, uint32_t millivolts, uint32_t *voted)
{
	const uint32_t at = darwin_soc_rpmh_address(name);
	const uint32_t address[3] = { at + VRM_VOLTAGE, at + VRM_ENABLE, at + VRM_MODE };
	const uint32_t value[3] = { millivolts, 1, VRM_MODE_LDO_HPM };
	const char *problem;

	/* (the kind of a resource is in bits 18:16 of its address: cmd-db.c's cmd_db_read_slave_id()) */
	if (at == 0 || (at >> 16 & 0x7) != CMD_DB_VRM) {
		return SOC_SAYS_NO_REGULATOR;
	}
	problem = darwin_soc_rpmh_ask(address, value, name[0] == 'l' || name[0] == 'L' ? 3 : 2, false);
	if (darwin_soc_rpmh_sent(problem)) {
		*voted = at;
	}
	return problem;
}

const char *
darwin_soc_regulator_off(uint32_t *voted, bool leaving)
{
	const uint32_t address = *voted + VRM_ENABLE, off = 0;
	const char *problem;

	if (*voted == 0) {
		return NULL;
	}
	problem = darwin_soc_rpmh_ask(&address, &off, 1, leaving);
	if (problem == NULL) {
		*voted = 0;
	}
	return problem;
}
