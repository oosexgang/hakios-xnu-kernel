/*
 * The SoC's buses as RPMh clocks them: a bandwidth vote on a bus clock manager ("BCM": MC0 the memory's
 * clock, SH0 the hub in front of it, CN0 the configuration bus, ACV the memory kept on for a processor...),
 * the way Linux's drivers/interconnect/qcom/icc-rpmh.c and bcm-voter.c cast one. What ddr.c does for the
 * memory and the GPU's tables of bus votes spell out, once.
 *
 * A BCM is looked up by name in the command database (bsd/dev/board/soc/cmd_db.h), with its own data there:
 *
 *   unit       what one step of a vote is worth (bcm_db.unit)
 *   width      the bus's width the votes are counted in (bcm_db.width)
 *   vcd        the voltage and clock domain it is in: the BCMs of one domain change together
 *
 * A vote is two numbers of 14 bits, in the BCM's own units: x the average bandwidth, y the peak; the BCM
 * takes the highest of its levels the vote reaches. From what a part needs -- kB/s on average and at
 * peak on a bus of so many bytes and channels, as the interconnect framework hands them to icc-rpmh.c --
 * it is (bcm_aggregate())
 *
 *   x = avg * width / (buswidth * channels) * 1000 / unit,  y = peak * width / buswidth * 1000 / unit
 *
 * the largest of the parts' on one BCM, and never 0 for a demand that is not 0. A BCM switched by a mask
 * (ACV: Linux's enable_mask) is voted for with the mask as its peak while anybody needs it.
 *
 * A request goes to RPMh as one command a BCM (tcs_cmd_gen()): commit [30], valid [29] (clear: no
 * request of ours), x [27:14], y [13:0]; the BCMs sorted by domain, the last of each domain with the
 * commit that makes the domain change. It is sent through bsd/dev/board/soc/rpmh.h's first slot set: whoever sends
 * holds darwin_rpmh_lock() (not on the way back to the loader). As qcom_vreg.h does for supplies, a vote
 * counts as cast once sent, answered or not, and as withdrawn only when RPMh has said done.
 *
 * Which BCM a part needs, and how much, is the driver's or the board's; nothing here is one chip's. The
 * file that includes this one has rd() and wr() (board/mmio.h), for bsd/dev/board/soc/rpmh.h, and maps the command
 * database itself.
 */
#ifndef DARWIN_QCOM_ICC_H
#define DARWIN_QCOM_ICC_H

#include <stdbool.h>
#include <stdint.h>

#include "cmd_db.h"
#include "log.h"
#include "rpmh.h"

#define BCM_TCS_CMD_COMMIT      (1u << 30)
#define BCM_TCS_CMD_VALID       (1u << 29)
#define BCM_TCS_CMD_VOTE_MASK   0x3fffu
#define BCM_TCS_CMD(commit, x, y) \
	(((commit) ? BCM_TCS_CMD_COMMIT : 0) | ((x) != 0 || (y) != 0 ? BCM_TCS_CMD_VALID : 0) | \
	 ((uint32_t)(x) & BCM_TCS_CMD_VOTE_MASK) << 14 | ((uint32_t)(y) & BCM_TCS_CMD_VOTE_MASK))
#define ICC_VOTE_SCALE          1000            /* bcm->vote_scale's default */
#define ICC_SAYS_REFUSED        "a bus clock manager of the request was not found; nothing sent"

/* one bus clock manager, as a driver keeps it */
struct darwin_icc_bcm {
	const char *    name;           /* in the command database: "MC0", "SH0", "ACV" */
	uint32_t        address;        /* RPMh's for it; 0: not looked up, or not there */
	uint32_t        unit;           /* its own data in the command database */
	uint16_t        width;
	uint8_t         vcd;
	uint32_t        enable_mask;    /* switched by a mask, not by bandwidth (ACV); 0: by bandwidth */
	bool            keepalive;      /* never voted to nothing: 1 at least (Linux's keepalive BCMs) */
	uint32_t        x, y;           /* the vote to send, in its units */
	bool            voted;          /* a vote of ours may be in force: to be given back */
};

/* what one part needs of a bus behind a BCM (icc-rpmh.c's node: sum_avg, max_peak, buswidth, channels) */
struct darwin_icc_demand {
	uint64_t        avg_kbps, peak_kbps;
	uint16_t        buswidth;       /* bytes */
	uint8_t         channels;
};

/*
 * The BCM of that name and its own data, from the command database the driver mapped. `enable_mask' 0
 * for a BCM voted for by bandwidth. False, and said, when the database has none, one of another kind,
 * or one without a unit and a width (its votes could not be counted).
 */
static inline bool __attribute__((unused))
darwin_icc_find(struct darwin_icc_bcm *b, const struct cmd_db_header *db, uint32_t size, const char *name, uint32_t enable_mask)
{
	const struct cmd_db_entry *entry;
	const uint8_t *aux;
	unsigned slave = 0, length = 0;

	b->name = name;
	b->address = 0;
	b->enable_mask = enable_mask;
	b->x = b->y = 0;
	entry = darwin_cmd_db_find(db, size, name, CMD_DB_BCM, &slave);
	if (entry == NULL) {
		darwin_say("icc: RPMh has no bus clock manager %s\n", name);
		return false;
	}
	aux = darwin_cmd_db_data(db, size, slave, entry, &length);
	if (aux == NULL || length < 7) {
		darwin_say("icc: %s (%#x) has no data of its own (%u bytes)\n", name, entry->address, length);
		return false;
	}
	/* (struct bcm_db: unit, width, vcd, little-endian and packed: read a byte at a time) */
	b->unit = (uint32_t)aux[0] | (uint32_t)aux[1] << 8 | (uint32_t)aux[2] << 16 | (uint32_t)aux[3] << 24;
	b->width = (uint16_t)(aux[4] | aux[5] << 8);
	b->vcd = aux[6];
	if (b->unit == 0 || b->width == 0) {
		darwin_say("icc: %s (%#x): unit %u, width %u: no vote can be counted\n", name, entry->address, b->unit, b->width);
		return false;
	}
	b->address = entry->address;
	return true;
}

/* bcm_div(): a division that keeps a small vote from being lost */
static inline uint64_t
darwin_icc_div(uint64_t n, uint64_t base)
{
	if (base == 0) {
		return 0;
	}
	return n != 0 && n < base ? 1 : n / base;
}

/*
 * The vote of a BCM for what `count' parts need of it (bcm_aggregate(), bcm_aggregate_mask()): the
 * largest average and the largest peak, in the BCM's units, 14 bits at most.
 */
static inline void __attribute__((unused))
darwin_icc_aggregate(struct darwin_icc_bcm *b, const struct darwin_icc_demand *d, unsigned count)
{
	uint64_t avg = 0, peak = 0;

	b->x = b->y = 0;
	if (b->enable_mask != 0) {
		for (unsigned i = 0; i < count; i++) {
			if (d[i].avg_kbps != 0 || d[i].peak_kbps != 0) {
				b->y = b->enable_mask;
				break;
			}
		}
		if (b->keepalive) {
			b->x = b->y = b->enable_mask;
		}
		return;
	}
	for (unsigned i = 0; i < count; i++) {
		uint64_t a = darwin_icc_div(d[i].avg_kbps * b->width, (uint64_t)d[i].buswidth * (d[i].channels ? d[i].channels : 1));
		uint64_t p = darwin_icc_div(d[i].peak_kbps * b->width, d[i].buswidth);

		avg = a > avg ? a : avg;
		peak = p > peak ? p : peak;
	}
	avg = darwin_icc_div(avg * ICC_VOTE_SCALE, b->unit);
	peak = darwin_icc_div(peak * ICC_VOTE_SCALE, b->unit);
	if (b->keepalive && avg == 0 && peak == 0) {
		avg = peak = 1;
	}
	b->x = avg > BCM_TCS_CMD_VOTE_MASK ? BCM_TCS_CMD_VOTE_MASK : (uint32_t)avg;
	b->y = peak > BCM_TCS_CMD_VOTE_MASK ? BCM_TCS_CMD_VOTE_MASK : (uint32_t)peak;
}

/* A vote given in the BCM's own units (as ddr.c votes the most there is: 0x3fff), 14 bits at most */
static inline void __attribute__((unused))
darwin_icc_raw(struct darwin_icc_bcm *b, uint32_t x, uint32_t y)
{
	b->x = x > BCM_TCS_CMD_VOTE_MASK ? BCM_TCS_CMD_VOTE_MASK : x;
	b->y = y > BCM_TCS_CMD_VOTE_MASK ? BCM_TCS_CMD_VOTE_MASK : y;
}

/*
 * The commands for `count' BCMs (at most RPMH_MOST_COMMANDS), sorted by domain as bcm_voter_commit()
 * sorts them, each domain's last with the commit (tcs_list_gen()). `order' is told which BCM each
 * command is. Returns how many commands there are.
 */
static inline unsigned __attribute__((unused))
darwin_icc_commands(struct darwin_icc_bcm *const *bcms, unsigned count, uint32_t *address, uint32_t *data, unsigned *order)
{
	unsigned n = 0;

	if (count > RPMH_MOST_COMMANDS) {
		return 0;
	}
	/* (an insertion sort of a handful, that keeps the caller's order within a domain) */
	for (unsigned i = 0; i < count; i++) {
		unsigned at = n++;

		while (at > 0 && bcms[order[at - 1]]->vcd > bcms[i]->vcd) {
			order[at] = order[at - 1];
			at--;
		}
		order[at] = i;
	}
	for (unsigned i = 0; i < n; i++) {
		const struct darwin_icc_bcm *b = bcms[order[i]];
		bool commit = i + 1 == n || bcms[order[i + 1]]->vcd != b->vcd;

		address[i] = b->address;
		data[i] = BCM_TCS_CMD(commit, b->x, b->y);
	}
	return n;
}

/*
 * The votes of `count' BCMs sent in one request through the sequencer at `rsc' (its slot sets at
 * `tcs_offset'), the caller holding darwin_rpmh_lock(). NULL when RPMh has said done, else what went
 * wrong; a BCM that was not found refuses the whole request (ICC_SAYS_REFUSED, nothing sent). Each BCM's
 * `voted' follows: a vote that is not 0 cast once sent, a vote of 0 (no request) withdrawn once done.
 */
static inline const char * __attribute__((unused))
darwin_icc_send(vm_offset_t rsc, uint32_t tcs_offset, struct darwin_icc_bcm *const *bcms, unsigned count)
{
	uint32_t address[RPMH_MOST_COMMANDS], data[RPMH_MOST_COMMANDS];
	unsigned order[RPMH_MOST_COMMANDS], n;
	const char *problem;
	bool sent, done;

	for (unsigned i = 0; i < count && i < RPMH_MOST_COMMANDS; i++) {
		if (bcms[i]->address == 0) {
			darwin_say("icc: %s was not found: the request is not sent\n", bcms[i]->name);
			return ICC_SAYS_REFUSED;
		}
	}
	n = darwin_icc_commands(bcms, count, address, data, order);
	if (n == 0) {
		return RPMH_SAYS_NOT_ONE;
	}
	problem = darwin_rpmh_send_rsc(rsc, tcs_offset, address, data, n);
	done = problem == NULL;
	sent = done || strcmp(problem, RPMH_SAYS_NO_ANSWER) == 0;      /* (the words, not where they are) */
	for (unsigned i = 0; i < n; i++) {
		struct darwin_icc_bcm *b = bcms[i];

		if ((b->x != 0 || b->y != 0) && sent) {
			b->voted = true;
		} else if (b->x == 0 && b->y == 0 && done) {
			b->voted = false;
		}
	}
	if (problem != NULL) {
		darwin_say("icc: the votes on %u bus clock managers, the first %s: %s\n", n, bcms[0]->name, problem);
	}
	return problem;
}

#endif /* DARWIN_QCOM_ICC_H */
