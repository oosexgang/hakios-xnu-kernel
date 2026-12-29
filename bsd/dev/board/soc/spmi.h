/*
 * The SoC's PMIC arbiter, versions 5, 7 and 8: the way to the SPMI bus the PMICs sit on. What every driver
 * that reaches a PMIC shares: where the arbiter's registers are, how a channel is found, how one
 * transfer is started and what its status says.
 *
 * What a driver keeps to itself: when it takes the bus (darwin_spmi_lock(), one transfer at a time
 * for all of them), whether it asks again after a dropped transfer, what it counts and what it says
 * in its log.
 *
 * Where the blocks are comes from the SoC file's spmi { } (darwin_board()->spmi); nothing here is one
 * phone's. Register layout: Linux drivers/spmi/spmi-pmic-arb.c.
 *
 *   core        0x000 the version, 0x004 the number of channels, 0x900 + 4n which peripheral channel n is
 *   cnfg        0x700 + 4n which system may write through channel n
 *   observer    reads: 0x10000 per system, 0x80 per channel in it; a command at 0x00, the status at
 *               0x08, the bytes read at 0x18 and 0x1c
 *   channels    writes: 0x10000 per channel; the bytes at 0x10, then a command at 0x00, the status at 0x08
 *
 * Version 7 (what the arbiter's version register says; the SoC file has the same blocks as for version 5)
 * has two buses behind one arbiter, each with its own cnfg block: the SoC file's cnfg is that of the bus
 * its spmi { } names with `bus' (0 if left out; the device tree's "qcom,bus-id"). The arbiter numbers the
 * channels of both buses in one row, the first bus's first; here a driver counts a bus's channels from 0,
 * as on the other versions, and this file adds what is before them (`first').
 *   core        0x000 the version, 0x004 the number of channels of the first bus, 0x008 of the second,
 *               0x2000 + 4n which peripheral channel n of the arbiter is (the word of version 5)
 *   cnfg        4n which system may write through the bus's channel n (counted from the bus's first)
 *   observer    0x8000 per system, 0x20 per channel of the arbiter in it; the same registers as above
 *   channels    0x1000 per channel of the arbiter, the same registers as above
 * Seen on chenfeng (SM8635): version 0x70010000, 896 channels on the first bus. Linux allows a
 * version 7 arbiter 1024 channels in all (PMIC_ARB_MAX_PERIPHS_V7), twice version 5's 512; the
 * table at 0x2000 then runs to 0x3000. The owners' table counted from the bus's first channel, and
 * the second bus's count at 0x008, are the two this is least sure of.
 *
 * Version 8 (an SoC file whose spmi { } has channel-map) keeps its tables apart:
 *   channel-map 4n which peripheral channel n is ([12:0] slave << 8 | peripheral)
 *   cnfg        4n which system may write through channel n
 *   observer    0x20 per channel, the same registers as above (one system's block: EE 0 only)
 *   channels    0x200 per channel, the same registers as above
 *
 * The file that includes this one defines rd(address) and wr(address, value) first, as functions or
 * as macros: a driver's test puts a model of the arbiter behind them (tests/spmi_model.h).
 */
#ifndef DARWIN_SPMI_H
#define DARWIN_SPMI_H

/* one transfer at a time through the arbiter for this system, whichever PMIC it is for (bsd/dev/board/input/buttons.c) */
void darwin_spmi_lock(void);
void darwin_spmi_unlock(void);

#include "board.h"

#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_SIZE       0x10000UL       /* one system's part of the observer block */
#define ARB_OBSERVER_CHANNEL    0x80UL          /* one channel's part of that */
#define ARB_WRITE_CHANNEL       0x10000UL       /* one channel's part of the channels block */
#define ARB_WRITE_SIZE          0x1000UL        /* ... of which its registers are the beginning */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u     /* what is here is version 5's; 7 moved things again */
#define ARB_VERSION_7           0x70000000u
#define ARB_V7_CORE_SIZE        0x3000UL        /* the version, the two counts, and the table of 1024 channels at 0x2000 */
#define ARB_V7_MAX_CHANNELS     1024            /* Linux's PMIC_ARB_MAX_PERIPHS_V7; chenfeng's first bus has 896 */
#define ARB_V7_FEATURES1        0x008           /* [10:0] the number of channels of the second bus */
#define ARB_V7_CHANNEL(n)       (0x2000 + 4 * (n))      /* core: the word ARB_CHANNEL(n) is in version 5 */
#define ARB_V7_OBSERVER_SIZE    0x8000UL        /* one system's part of the observer block */
#define ARB_V7_OBSERVER_CHANNEL 0x20UL
#define ARB_V7_WRITE_CHANNEL    0x1000UL
#define ARB_FEATURES            0x004           /* [10:0] the number of channels */
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* core: [19:8] slave and peripheral, [24] interrupts go to the owner */
#define ARB_CHANNEL_INTERRUPTS  (1u << 24)
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* cnfg: [2:0] the system that may write through channel n */
#define ARB_MAX_CHANNELS        512
#define ARB_VERSION_8           0x80000000u
#define ARB_V8_TABLE_SIZE       0x8000UL        /* channel-map and cnfg: 4 bytes a channel */
#define ARB_V8_OBSERVER_CHANNEL 0x20UL
#define ARB_V8_WRITE_CHANNEL    0x200UL

/* a channel's registers, in the observer block (reads) and in the channels block (writes) alike */
#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10            /* the bytes to write, the first in the lowest byte */
#define CHANNEL_WDATA1          0x14            /* ... the fifth to the eighth */
#define OBSERVER_DATA0          0x18            /* the bytes read, the first in the lowest byte */
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_WRITE           (0u << 27)      /* "extended register write long"; [11:4] register, [2:0] bytes - 1 */
#define COMMAND_READ            (1u << 27)      /* "extended register read long", the same fields */
#define ARB_TRANSFER_TIMEOUT_US 2000            /* a transfer takes some tens of microseconds */

/* what darwin_spmi_problem() says; a driver that asks again after a dropped transfer compares with the last */
#define SPMI_SAYS_NO_ANSWER     "no answer from the arbiter"
#define SPMI_SAYS_DENIED        "the arbiter refuses"
#define SPMI_SAYS_FAILED        "the transfer failed (nobody at that address?)"
#define SPMI_SAYS_DROPPED       "the transfer was dropped"
#define SPMI_SAYS_NOT_ONE       "a transfer is one to eight registers"

struct darwin_spmi {
	vm_offset_t     core, cnfg;
	vm_offset_t     map;            /* version 8: the table of channels; 0 for versions 5 and 7 */
	vm_offset_t     observer;       /* this system's part of the block */
	uint32_t        system;         /* who we are to the arbiter: the device tree's "qcom,ee" */
	uint32_t        version;
	uint32_t        channels;       /* how many to look through: the bus's own, counted from 0 */
	uint32_t        first;          /* version 7: the arbiter's number of the bus's channel 0; 0 otherwise */
};

/* an arbiter mapped as version 7's (no table of channels apart, and the version says so) */
static inline bool
darwin_spmi_is_v7(const struct darwin_spmi *arb)
{
	return arb->map == 0 && arb->version >= ARB_VERSION_7 && arb->version < ARB_VERSION_8;
}

/*
 * Version 7, its core mapped and its version read: the bus the SoC file names. Not taken: a bus other
 * than the two, one the arbiter says has no channels (there is then no saying how long its table of
 * owners is), or more channels than a version 7 arbiter has.
 */
static inline bool
darwin_spmi_map_v7(struct darwin_spmi *arb, const struct darwin_board *board)
{
	uint32_t before = 0;

	arb->channels = rd(arb->core + ARB_FEATURES) & 0x7ff;
	if (board->spmi.bus == 1) {
		before = arb->channels;
		arb->channels = rd(arb->core + ARB_V7_FEATURES1) & 0x7ff;
	}
	if (board->spmi.bus > 1 || arb->channels == 0 || before + arb->channels > ARB_V7_MAX_CHANNELS) {
		return false;
	}
	arb->first = before;
	arb->core = ml_io_map(board->spmi.core, ARB_V7_CORE_SIZE);      /* (with its table of channels, further in) */
	arb->cnfg = ml_io_map(board->spmi.cnfg, 4 * arb->channels);
	arb->observer = ml_io_map(board->spmi.observer + ARB_V7_OBSERVER_SIZE * arb->system, ARB_V7_OBSERVER_SIZE);
	return arb->core != 0 && arb->cnfg != 0 && arb->observer != 0;
}

/*
 * Map the arbiter the board has and read its version. False if the board has none, or one of a
 * version this code does not know: `version' says which, 0 for no arbiter (a board nobody described
 * has none). False as well for a SoC file that names a second bus (`bus') of an arbiter that is not of
 * version 7: only that one is known here to have two.
 */
static inline bool
darwin_spmi_map(struct darwin_spmi *arb)
{
	const struct darwin_board *board = darwin_board();

	arb->version = 0;
	arb->channels = 0;
	arb->map = 0;
	arb->first = 0;
	if (board == NULL || board->spmi.core == 0 || board->spmi.cnfg == 0 || board->spmi.observer == 0) {
		return false;
	}
	arb->system = board->spmi.ee;
	arb->core = ml_io_map(board->spmi.core, ARB_CORE_SIZE);
	if (board->spmi.channel_map != 0) {
		arb->version = rd(arb->core + ARB_VERSION);
		arb->channels = rd(arb->core + ARB_FEATURES) & 0x1fff;
		if (arb->version < ARB_VERSION_8 || arb->system != 0 || arb->channels == 0 ||
		    arb->channels > ARB_V8_TABLE_SIZE / 4 || board->spmi.bus != 0) {
			return false;
		}
		arb->map = ml_io_map(board->spmi.channel_map, ARB_V8_TABLE_SIZE);
		arb->cnfg = ml_io_map(board->spmi.cnfg, ARB_V8_TABLE_SIZE);
		arb->observer = ml_io_map(board->spmi.observer, arb->channels * ARB_V8_OBSERVER_CHANNEL);
		return arb->map != 0 && arb->cnfg != 0 && arb->observer != 0;
	}
	arb->version = rd(arb->core + ARB_VERSION);
	if (darwin_spmi_is_v7(arb)) {
		return darwin_spmi_map_v7(arb, board);
	}
	arb->cnfg = ml_io_map(board->spmi.cnfg, ARB_CNFG_SIZE);
	arb->observer = ml_io_map(board->spmi.observer + ARB_OBSERVER_SIZE * arb->system, ARB_OBSERVER_SIZE);
	arb->channels = rd(arb->core + ARB_FEATURES) & 0x7ff;
	if (arb->channels == 0 || arb->channels > ARB_MAX_CHANNELS) {
		arb->channels = ARB_MAX_CHANNELS;
	}
	return arb->version >= ARB_VERSION_5 && arb->version < ARB_VERSION_7 && board->spmi.bus == 0;
}

/* which peripheral the bus's channel n is (slave << 8 | peripheral), or 0 for a channel that is nobody's */
static inline uint32_t
darwin_spmi_channel_map(const struct darwin_spmi *arb, uint32_t n)
{
	if (arb->map != 0) {
		return (rd(arb->map + 4 * n) & 0x1fff) << 8;   /* (in version 5's place, for SPMI_ID_OF) */
	}
	if (darwin_spmi_is_v7(arb)) {
		return rd(arb->core + ARB_V7_CHANNEL(arb->first + n));
	}
	return rd(arb->core + ARB_CHANNEL(n));
}

#define SPMI_ID_OF(map)         (((map) >> 8) & 0xfff)

/* the system that may write through channel n */
static inline uint32_t
darwin_spmi_channel_owner(const struct darwin_spmi *arb, uint32_t n)
{
	return rd(arb->cnfg + (arb->map != 0 || darwin_spmi_is_v7(arb) ? 4 * n : ARB_OWNER(n))) & 7;
}

/*
 * The bus's channel of a peripheral (`id': slave << 8 | peripheral), as Linux's spmi-pmic-arb.c chooses
 * one when several are that peripheral's, one per system that may write to it: the first, unless a later
 * one is this system's. -1: none is. `ours', if not NULL, says whether the one chosen may be written
 * through (else only read). What each driver of a PMIC's peripheral had its own loop for.
 */
static inline int
darwin_spmi_find(const struct darwin_spmi *arb, uint16_t id, bool *ours)
{
	int found = -1;
	bool writable = false;

	for (uint32_t n = 0; n < arb->channels; n++) {
		uint32_t map = darwin_spmi_channel_map(arb, n);
		bool mine;

		if (map == 0 || SPMI_ID_OF(map) != id) {
			continue;
		}
		mine = darwin_spmi_channel_owner(arb, n) == arb->system;
		if (found < 0 || mine) {
			found = (int)n;
			writable = mine;
		}
	}
	if (ours != NULL) {
		*ours = writable;
	}
	return found;
}

/* where channel n's registers for reading are (mapped with the arbiter) */
static inline vm_offset_t
darwin_spmi_observer(const struct darwin_spmi *arb, uint32_t n)
{
	if (darwin_spmi_is_v7(arb)) {
		return arb->observer + ARB_V7_OBSERVER_CHANNEL * (arb->first + n);
	}
	return arb->observer + (arb->map != 0 ? ARB_V8_OBSERVER_CHANNEL : ARB_OBSERVER_CHANNEL) * n;
}

/* map channel n's registers for writing (of the arbiter darwin_spmi_map() took); 0 for a board whose SoC
 * file does not say where they are */
static inline vm_offset_t
darwin_spmi_map_write(const struct darwin_spmi *arb, uint32_t n)
{
	const struct darwin_board *board = darwin_board();

	if (board == NULL || board->spmi.channels == 0) {
		return 0;
	}
	if (board->spmi.channel_map != 0) {
		return ml_io_map(board->spmi.channels + ARB_V8_WRITE_CHANNEL * n, ARB_V8_WRITE_CHANNEL);
	}
	if (darwin_spmi_is_v7(arb)) {
		return ml_io_map(board->spmi.channels + ARB_V7_WRITE_CHANNEL * (arb->first + n), ARB_V7_WRITE_CHANNEL);
	}
	return ml_io_map(board->spmi.channels + ARB_WRITE_CHANNEL * n, ARB_WRITE_SIZE);
}

/* what a transfer's status says went wrong, or NULL */
static inline const char *
darwin_spmi_problem(uint32_t status)
{
	return !(status & STATUS_DONE) ? SPMI_SAYS_NO_ANSWER : (status & STATUS_DENIED) ? SPMI_SAYS_DENIED :
	       (status & STATUS_FAILURE) ? SPMI_SAYS_FAILED : (status & STATUS_DROPPED) ? SPMI_SAYS_DROPPED : NULL;
}

/* wait for the transfer started on that channel; its status, without STATUS_DONE if it never ended */
static inline uint32_t
darwin_spmi_wait(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(ARB_TRANSFER_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return status;
}

/*
 * One read: `count' (1 to 8) registers of the channel's peripheral, from `reg' on. The caller holds
 * the bus. NULL, or what went wrong, and then `bytes' is as it was.
 */
static inline const char *
darwin_spmi_read(vm_offset_t channel, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem;
	uint32_t data[2];

	wr(channel + CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	problem = darwin_spmi_problem(darwin_spmi_wait(channel));
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	if (problem == NULL) {
		for (uint32_t i = 0; i < count; i++) {
			bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
		}
	}
	return problem;
}

/* One write of one register, through a channel mapped for writing. The caller holds the bus. */
static inline const char *
darwin_spmi_write(vm_offset_t channel, uint8_t reg, uint8_t value)
{
	wr(channel + CHANNEL_WDATA0, value);
	wr(channel + CHANNEL_COMMAND, COMMAND_WRITE | (uint32_t)reg << 4);
	return darwin_spmi_problem(darwin_spmi_wait(channel));
}

/*
 * One write of `count' (1 to 8) registers from `reg' on, in one transfer, as Linux's pmic_arb_write_cmd()
 * makes it: for what the peripheral takes as one value over several registers (a regulator's set point,
 * low byte and high byte), which written one at a time would be in force half-changed between the two.
 * The caller holds the bus.
 */
static inline const char *
darwin_spmi_write_bytes(vm_offset_t channel, uint8_t reg, const uint8_t *bytes, uint32_t count)
{
	uint32_t data[2] = { 0, 0 };

	if (count == 0 || count > 8) {
		return SPMI_SAYS_NOT_ONE;
	}
	for (uint32_t i = 0; i < count; i++) {
		data[i / 4] |= (uint32_t)bytes[i] << (8 * (i % 4));
	}
	wr(channel + CHANNEL_WDATA0, data[0]);
	if (count > 4) {
		wr(channel + CHANNEL_WDATA1, data[1]);
	}
	wr(channel + CHANNEL_COMMAND, COMMAND_WRITE | (uint32_t)reg << 4 | (count - 1));
	return darwin_spmi_problem(darwin_spmi_wait(channel));
}

#endif /* DARWIN_SPMI_H */
