/*
 * The SoC's supplies as RPMh switches them: a PMIC's regulators (VRM: a voltage, an enable, a mode) and
 * the rails asked for by level (ARC: CX, MX, GFX..., a "corner" by its place in the rail's list of
 * levels). What the drivers that power a part each wrote out -- the touch controllers', Bluetooth's,
 * the camera's, the audio DSP's and the GPU's -- once: the resource looked up in the command database
 * and checked to be of its kind, the request built, a value it cannot have refused before anything is
 * sent, and what this processor still asks for remembered so that it can be given back.
 *
 * As Linux's drivers/regulator/qcom-rpmh-regulator.c (VRM) and drivers/pmdomain/qcom/rpmhpd.c (ARC):
 *
 *   VRM        resource + 0x0 the voltage in mV, + 0x4 enable, + 0x8 the PMIC's mode (PMIC4_/PMIC5_ below)
 *   ARC        resource + 0x0 the place of the level in the command database's list for the rail (its
 *              "aux data": up to sixteen levels, RPMH_REGULATOR_LEVEL_ below): a level the list does not
 *              have is asked for as the next above it
 *
 * Several supplies go in one request (up to sixteen writes), sent through bsd/dev/board/soc/rpmh.h's first slot
 * set: whoever sends holds darwin_rpmh_lock() (not on the way back to the loader, when the other cores
 * are stopped). A request with one refused write in it is not sent at all.
 *
 * A vote counts as cast once it was sent, whether or not RPMh answered (a request without an answer
 * was triggered all the same and may be in force); it counts as withdrawn only when RPMh has said done
 * to the withdrawal. So a driver that gives back what `voted' says it holds, at its end and again on
 * the way back to the loader, leaves nothing of its own behind.
 *
 * A regulator that RPMh does not hold -- one of a PMIC the application processor owns, or one another
 * processor left as it was -- is switched in the PMIC itself, over SPMI (bsd/dev/board/soc/spmi.h): its peripheral's
 * registers, as Linux's qcom_spmi-regulator.c has them for PMIC5's regulators (and PM8008's, which are
 * the same behind I2C):
 *
 *   0x04 type, 0x05 subtype; 0x08 status, [7] ready; 0x40, 0x41 the set point in mV, low byte first;
 *   0x45 the mode (PMIC5_LDO_MODE_..., PMIC5_SMPS_MODE_...); 0x46 enable, [7]
 *
 * What was there before this driver first changed it is kept, and put back by darwin_pmic_vreg_restore().
 * A transfer at a time, whoever asks: the caller holds darwin_spmi_lock(). The PMIC4 generation's
 * regulators set their voltage otherwise (a range and a step); they are not covered.
 *
 * Which supply a part has, at what voltage, is the board's (board.dts) and never this file's; the
 * ranges below are those of the PMIC's kinds of regulator, which are the same on every phone.
 *
 * The file that includes this one has rd() and wr() (board/mmio.h), for bsd/dev/board/soc/rpmh.h and bsd/dev/board/soc/spmi.h,
 * and maps the command database itself (it is memory: see bsd/dev/board/soc/cmd_db.h).
 */
#ifndef DARWIN_QCOM_VREG_H
#define DARWIN_QCOM_VREG_H

#include <stdbool.h>
#include <stdint.h>

#include "cmd_db.h"
#include "kernel.h"
#include "log.h"
#include "rpmh.h"
#include "spmi.h"  /* (which wants kernel.h's ml_io_map()) */
#include "time.h"

#define VRM_VOLTAGE             0x0
#define VRM_ENABLE              0x4
#define VRM_MODE                0x8
#define ARC_LEVEL               0x0

/* a VRM's mode, as RPMh tells the PMIC (qcom-rpmh-regulator.c) */
#define PMIC4_LDO_MODE_LPM      5
#define PMIC4_LDO_MODE_HPM      7
#define PMIC4_SMPS_MODE_PFM     5
#define PMIC4_SMPS_MODE_AUTO    6
#define PMIC4_SMPS_MODE_PWM     7
#define PMIC5_LDO_MODE_RETENTION 3
#define PMIC5_LDO_MODE_LPM      4
#define PMIC5_LDO_MODE_HPM      7
#define PMIC5_SMPS_MODE_PFM     4
#define PMIC5_SMPS_MODE_AUTO    6
#define PMIC5_SMPS_MODE_PWM     7
#define PMIC5_BOB_MODE_PASS     2
#define PMIC5_BOB_MODE_PFM      4
#define PMIC5_BOB_MODE_AUTO     6
#define PMIC5_BOB_MODE_PWM      7

/* the levels a rail's list is made of (Linux include/dt-bindings/power/qcom-rpmpd.h) */
#define RPMH_REGULATOR_LEVEL_RETENTION  16
#define RPMH_REGULATOR_LEVEL_MIN_SVS    48
#define RPMH_REGULATOR_LEVEL_LOW_SVS    64
#define RPMH_REGULATOR_LEVEL_SVS        128
#define RPMH_REGULATOR_LEVEL_SVS_L1     192
#define RPMH_REGULATOR_LEVEL_NOM        256
#define RPMH_REGULATOR_LEVEL_NOM_L1     320
#define RPMH_REGULATOR_LEVEL_TURBO      384
#define RPMH_REGULATOR_LEVEL_TURBO_L1   416

#define VREG_MOST_LEVELS        16              /* rpmhpd.c: RPMH_ARC_MAX_LEVELS */
#define VREG_SAYS_REFUSED       "a write of the request was refused; nothing sent"

/* What a kind of PMIC regulator can be set to: from min_mv to max_mv in steps of step_mv */
struct darwin_vreg_range {
	uint16_t        min_mv, max_mv, step_mv;
};

/* the kinds of PMIC5 regulator (qcom-rpmh-regulator.c's pmic5_* tables: their REGULATOR_LINEAR_RANGE) */
#define VREG_PMIC5_PLDO         ((struct darwin_vreg_range){ 1504, 3544, 8 })   /* 1504000 + 255 * 8000 */
#define VREG_PMIC5_NLDO         ((struct darwin_vreg_range){ 320, 1304, 8 })    /* 320000 + 123 * 8000 */
#define VREG_PMIC5_HFSMPS510    ((struct darwin_vreg_range){ 320, 2040, 8 })    /* 320000 + 215 * 8000 */
#define VREG_PMIC5_FTSMPS510    ((struct darwin_vreg_range){ 300, 1352, 4 })    /* 300000 + 263 * 4000 */
#define VREG_PMIC5_HFSMPS515    ((struct darwin_vreg_range){ 320, 4080, 16 })   /* 320000 + 235 * 16000 */
#define VREG_PMIC5_BOB          ((struct darwin_vreg_range){ 3000, 3992, 32 })  /* 3000000 + 31 * 32000 */

/* one supply, as a driver keeps it */
struct darwin_vreg {
	const char *    name;           /* in the command database: "ldoc2", "smpa4", "cx.lvl" */
	uint32_t        address;        /* RPMh's for it; 0: not looked up, or not there */
	uint8_t         kind;           /* CMD_DB_VRM or CMD_DB_ARC */
	bool            voted;          /* a vote of ours may be in force: to be given back */
	uint16_t        levels[VREG_MOST_LEVELS];       /* an ARC rail's list */
	unsigned        level_count;
};

/* A request being built: its writes, and whose each is */
struct darwin_vreg_request {
	unsigned                count;
	bool                    refused;        /* a write was refused: the request is not sent */
	uint32_t                address[RPMH_MOST_COMMANDS], data[RPMH_MOST_COMMANDS];
	struct darwin_vreg *    of[RPMH_MOST_COMMANDS];
	bool                    on[RPMH_MOST_COMMANDS];        /* a vote cast, or withdrawn */
};

/* which kind of resource an address is (cmd-db.c: cmd_db_read_slave_id(), bits 18:16) */
#define VREG_KIND_OF(address)   (((address) >> 16) & 0x7)

/*
 * The supply of that name, of that kind (CMD_DB_VRM, CMD_DB_ARC), looked up in the command database
 * the driver mapped (`db', `size' bytes); for a rail, its levels too. False, and said, when the database
 * has none, or one of another kind, or a rail without levels.
 */
static inline bool __attribute__((unused))
darwin_vreg_find(struct darwin_vreg *v, const struct cmd_db_header *db, uint32_t size, const char *name, unsigned kind)
{
	uint32_t address;

	v->name = name;
	v->address = 0;
	v->kind = (uint8_t)kind;
	v->level_count = 0;
	if (!darwin_cmd_db_valid(db)) {
		darwin_say("vreg: %s: no command database\n", name);
		return false;
	}
	address = darwin_cmd_db_levels(db, size, name, kind == CMD_DB_ARC ? v->levels : NULL, VREG_MOST_LEVELS, &v->level_count);
	if (address == 0) {
		darwin_say("vreg: RPMh has no %s\n", name);
		return false;
	}
	if (VREG_KIND_OF(address) != kind) {
		darwin_say("vreg: %s (%#x) is a resource of kind %u, not %u\n", name, address, VREG_KIND_OF(address), kind);
		return false;
	}
	if (kind == CMD_DB_ARC && v->level_count == 0) {
		darwin_say("vreg: %s (%#x) lists no levels\n", name, address);
		return false;
	}
	v->address = address;
	return true;
}

/* one write into the request; false (and the request refused) when sixteen are there already */
static inline bool
darwin_vreg_add(struct darwin_vreg_request *r, struct darwin_vreg *v, uint32_t offset, uint32_t data, bool on)
{
	if (r->count >= RPMH_MOST_COMMANDS) {
		darwin_say("vreg: %s: a request holds sixteen writes\n", v->name);
		r->refused = true;
		return false;
	}
	r->address[r->count] = v->address + offset;
	r->data[r->count] = data;
	r->of[r->count] = v;
	r->on[r->count++] = on;
	return true;
}

static inline bool
darwin_vreg_refuse(struct darwin_vreg_request *r)
{
	r->refused = true;
	return false;
}

/*
 * The set point a regulator of that range takes for `mv': mv itself rounded up to a step, as the
 * regulator framework picks the lowest selector at or above what is asked. 0: out of its range.
 */
static inline uint32_t __attribute__((unused))
darwin_vreg_set_point(const struct darwin_vreg_range *range, uint32_t mv)
{
	uint32_t steps;

	if (range->step_mv == 0 || mv < range->min_mv || mv > range->max_mv) {
		return 0;
	}
	steps = (mv - range->min_mv + range->step_mv - 1) / range->step_mv;
	mv = range->min_mv + steps * range->step_mv;
	return mv <= range->max_mv ? mv : 0;
}

/*
 * A regulator on at `mv' in `mode': its voltage, its mode, its enable, in that order. `range' is what
 * the regulator's kind can be set to (NULL: whatever the board says is believed); a voltage outside it
 * refuses the whole request.
 */
static inline bool __attribute__((unused))
darwin_vreg_on(struct darwin_vreg_request *r, struct darwin_vreg *v, uint32_t mv, uint32_t mode,
    const struct darwin_vreg_range *range)
{
	uint32_t at = mv;

	if (v->address == 0 || v->kind != CMD_DB_VRM) {
		darwin_say("vreg: %s is no regulator RPMh was found to have\n", v->name);
		return darwin_vreg_refuse(r);
	}
	if (mv == 0 || (range != NULL && (at = darwin_vreg_set_point(range, mv)) == 0)) {
		darwin_say("vreg: %s cannot be set to %u mV (%u to %u)\n", v->name, mv, range != NULL ? range->min_mv : 0,
		    range != NULL ? range->max_mv : 0);
		return darwin_vreg_refuse(r);
	}
	if (mode > 7) {
		darwin_say("vreg: %s: no mode %u\n", v->name, mode);
		return darwin_vreg_refuse(r);
	}
	return darwin_vreg_add(r, v, VRM_VOLTAGE, at, true) && darwin_vreg_add(r, v, VRM_MODE, mode, true) &&
	       darwin_vreg_add(r, v, VRM_ENABLE, 1, true);
}

/*
 * The place in a rail's list of the level wanted: the first at or above it (rpmhpd.c). Above the top:
 * -1, or the top with `clamp' (what Linux does, and what the GPU's management unit is told of MX).
 */
static inline int __attribute__((unused))
darwin_vreg_level_index(const struct darwin_vreg *v, uint32_t level, bool clamp)
{
	for (unsigned i = 0; i < v->level_count; i++) {
		if (level <= v->levels[i]) {
			return (int)i;
		}
	}
	return clamp && v->level_count > 0 ? (int)v->level_count - 1 : -1;
}

/* A rail at `level' (RPMH_REGULATOR_LEVEL_...): its place in the list. One above the rail's top refuses the request. */
static inline bool __attribute__((unused))
darwin_vreg_level(struct darwin_vreg_request *r, struct darwin_vreg *v, uint32_t level)
{
	int at;

	if (v->address == 0 || v->kind != CMD_DB_ARC || v->level_count == 0) {
		darwin_say("vreg: %s is no rail RPMh was found to have\n", v->name);
		return darwin_vreg_refuse(r);
	}
	at = darwin_vreg_level_index(v, level, false);
	if (at < 0) {
		darwin_say("vreg: %s has no level %u (its top is %u)\n", v->name, level, v->levels[v->level_count - 1]);
		return darwin_vreg_refuse(r);
	}
	return darwin_vreg_add(r, v, ARC_LEVEL, (uint32_t)at, true);
}

/*
 * What this driver asks of a supply given back: a regulator's enable to 0, its voltage and mode left as
 * they were asked (as Linux's rpmh_regulator_disable() leaves them: a voltage of 0 is none the regulator
 * has, and with the enable off ours no longer keeps it on), a rail at its first place. Only what `voted'
 * says is ours; nothing is added for a supply never voted for.
 */
static inline bool __attribute__((unused))
darwin_vreg_off(struct darwin_vreg_request *r, struct darwin_vreg *v)
{
	if (!v->voted || v->address == 0) {
		return true;
	}
	if (v->kind == CMD_DB_ARC) {
		return darwin_vreg_add(r, v, ARC_LEVEL, 0, false);
	}
	return darwin_vreg_add(r, v, VRM_ENABLE, 0, false);
}

/*
 * The request sent through the sequencer at `rsc' (mapped; its slot sets at `tcs_offset': the SoC file's
 * rpmh { }), the caller holding darwin_rpmh_lock(). NULL when RPMh has said done, else what went wrong
 * (bsd/dev/board/soc/rpmh.h's RPMH_SAYS_..., or VREG_SAYS_REFUSED: nothing was sent). Each supply's `voted' follows:
 * cast once sent, withdrawn once done. The request is emptied, to be built again.
 */
static inline const char * __attribute__((unused))
darwin_vreg_send(vm_offset_t rsc, uint32_t tcs_offset, struct darwin_vreg_request *r)
{
	const char *problem;
	bool sent, done;

	if (r->refused || r->count == 0) {
		problem = r->refused ? VREG_SAYS_REFUSED : RPMH_SAYS_NOT_ONE;
		r->count = 0;
		r->refused = false;
		return problem;
	}
	problem = darwin_rpmh_send_rsc(rsc, tcs_offset, r->address, r->data, r->count);
	done = problem == NULL;
	sent = done || strcmp(problem, RPMH_SAYS_NO_ANSWER) == 0;      /* (the words, not where they are) */
	for (unsigned i = 0; i < r->count; i++) {
		if (r->on[i] && sent) {
			r->of[i]->voted = true;
		} else if (!r->on[i] && done) {
			r->of[i]->voted = false;
		}
	}
	if (problem != NULL) {
		darwin_say("vreg: a request of %u writes, the first to %s: %s\n", r->count, r->of[0]->name, problem);
	}
	r->count = 0;
	return problem;
}

/* ---- a PMIC's regulator over SPMI ------------------------------------------------------------------- */

#define PMIC_VREG_TYPE          0x04
#define PMIC_VREG_SUBTYPE       0x05
#define PMIC_VREG_STATUS1       0x08
#define PMIC_VREG_VSET_LB       0x40
#define PMIC_VREG_VSET_UB       0x41
#define PMIC_VREG_MODE          0x45
#define PMIC_VREG_ENABLE        0x46
#define PMIC_VREG_READY         (1u << 7)       /* STATUS1: it has reached its set point */
#define PMIC_VREG_ON            (1u << 7)       /* ENABLE */
#define PMIC_VREG_READY_US      1000            /* how long one may take to be ready once enabled */

/* the peripheral types that are regulators (qcom_spmi-regulator.c: enum spmi_regulator_type) */
#define PMIC_TYPE_BUCK          0x03
#define PMIC_TYPE_LDO           0x04
#define PMIC_TYPE_FTS           0x1c
#define PMIC_TYPE_ULT_LDO       0x21
#define PMIC_TYPE_ULT_BUCK      0x22

#define PMIC_VREG_SAYS_NOT_ONE  "the peripheral is no regulator"
#define PMIC_VREG_SAYS_RANGE    "a set point outside the regulator's range"
#define PMIC_VREG_SAYS_READ_ONLY "the regulator's channel is another system's: it is only read"
#define PMIC_VREG_SAYS_NOT_READY "the regulator does not become ready"

/* one regulator of a PMIC, as a driver keeps it */
struct darwin_pmic_vreg {
	const char *            name;           /* in what is said: the board's name for it, "ldo4" */
	vm_offset_t             read;           /* its channel in the observer (darwin_spmi_observer()) */
	vm_offset_t             write;          /* its channel mapped for writing (darwin_spmi_map_write()); 0: read only */
	struct darwin_vreg_range range;         /* what its kind can be set to */
	bool                    changed;        /* `was' holds what was there before this driver changed it */
	uint8_t                 was[4];         /* VSET_LB, VSET_UB, MODE, ENABLE as found */
};

/* what a regulator says of itself */
struct darwin_pmic_vreg_state {
	uint8_t         type, subtype, mode;
	uint32_t        mv;                     /* its set point */
	bool            enabled, ready;
};

static inline bool
darwin_pmic_vreg_type(uint8_t type)
{
	return type == PMIC_TYPE_BUCK || type == PMIC_TYPE_LDO || type == PMIC_TYPE_FTS || type == PMIC_TYPE_ULT_LDO ||
	       type == PMIC_TYPE_ULT_BUCK;
}

/* What the regulator says of itself: two reads, its type and status, its set point to its enable. NULL, or what went wrong. */
static inline const char * __attribute__((unused))
darwin_pmic_vreg_read(const struct darwin_pmic_vreg *p, struct darwin_pmic_vreg_state *s)
{
	uint8_t head[5], set[7];
	const char *problem;

	if ((problem = darwin_spmi_read(p->read, PMIC_VREG_TYPE, head, 5)) != NULL ||
	    (problem = darwin_spmi_read(p->read, PMIC_VREG_VSET_LB, set, 7)) != NULL) {
		return problem;
	}
	s->type = head[0];
	s->subtype = head[1];
	s->ready = (head[4] & PMIC_VREG_READY) != 0;
	s->mv = (uint32_t)set[0] | (uint32_t)set[1] << 8;
	s->mode = set[PMIC_VREG_MODE - PMIC_VREG_VSET_LB];
	s->enabled = (set[PMIC_VREG_ENABLE - PMIC_VREG_VSET_LB] & PMIC_VREG_ON) != 0;
	return darwin_pmic_vreg_type(s->type) ? NULL : PMIC_VREG_SAYS_NOT_ONE;
}

/* the regulator read and checked before a write: one that is not a regulator, or not ours to write, is refused */
static inline const char *
darwin_pmic_vreg_before(struct darwin_pmic_vreg *p, struct darwin_pmic_vreg_state *s)
{
	const char *problem;

	if (p->write == 0) {
		return PMIC_VREG_SAYS_READ_ONLY;
	}
	if ((problem = darwin_pmic_vreg_read(p, s)) != NULL) {
		darwin_say("vreg: PMIC regulator %s: %s (type %#x)\n", p->name, problem, s->type);
		return problem;
	}
	if (!p->changed) {
		p->was[0] = (uint8_t)s->mv;
		p->was[1] = (uint8_t)(s->mv >> 8);
		p->was[2] = s->mode;
		p->was[3] = s->enabled ? PMIC_VREG_ON : 0;
	}
	return NULL;
}

/*
 * The regulator's set point to `mv' (rounded up to its range's step) and, if `mode' is not negative, its
 * mode; the set point in one transfer, so that it is never in force half-changed. Out of its range:
 * refused, nothing written. NULL, or what went wrong.
 */
static inline const char * __attribute__((unused))
darwin_pmic_vreg_set(struct darwin_pmic_vreg *p, uint32_t mv, int mode)
{
	struct darwin_pmic_vreg_state s = { 0 };
	uint32_t at = darwin_vreg_set_point(&p->range, mv);
	const char *problem;

	if (at == 0 || mode > 7) {
		darwin_say("vreg: PMIC regulator %s cannot be set to %u mV (%u to %u), mode %d\n", p->name, mv, p->range.min_mv,
		    p->range.max_mv, mode);
		return PMIC_VREG_SAYS_RANGE;
	}
	if ((problem = darwin_pmic_vreg_before(p, &s)) != NULL) {
		return problem;
	}
	if (s.mv != at) {
		const uint8_t set[2] = { (uint8_t)at, (uint8_t)(at >> 8) };

		p->changed = true;
		if ((problem = darwin_spmi_write_bytes(p->write, PMIC_VREG_VSET_LB, set, 2)) != NULL) {
			return problem;
		}
	}
	if (mode >= 0 && s.mode != (uint8_t)mode) {
		p->changed = true;
		problem = darwin_spmi_write(p->write, PMIC_VREG_MODE, (uint8_t)mode);
	}
	return problem;
}

/*
 * The regulator on, and waited for until it says it is ready (PMIC_VREG_READY_US at most), or off. The
 * enable register's other bits are kept. NULL, or what went wrong.
 */
static inline const char * __attribute__((unused))
darwin_pmic_vreg_enable(struct darwin_pmic_vreg *p, bool on)
{
	struct darwin_pmic_vreg_state s = { 0 };
	const char *problem;
	uint8_t enable;

	if ((problem = darwin_pmic_vreg_before(p, &s)) != NULL) {
		return problem;
	}
	if (s.enabled != on) {
		if ((problem = darwin_spmi_read(p->read, PMIC_VREG_ENABLE, &enable, 1)) != NULL) {
			return problem;
		}
		p->changed = true;
		enable = on ? enable | PMIC_VREG_ON : enable & (uint8_t)~PMIC_VREG_ON;
		if ((problem = darwin_spmi_write(p->write, PMIC_VREG_ENABLE, enable)) != NULL) {
			return problem;
		}
	}
	for (uint32_t waited = 0; on; waited += 50) {
		uint8_t status = 0;

		if ((problem = darwin_spmi_read(p->read, PMIC_VREG_STATUS1, &status, 1)) != NULL) {
			return problem;
		}
		if (status & PMIC_VREG_READY) {
			break;
		}
		if (waited >= PMIC_VREG_READY_US) {
			darwin_say("vreg: PMIC regulator %s is not ready %u us after its enable (status %#x)\n", p->name, waited, status);
			return PMIC_VREG_SAYS_NOT_READY;
		}
		spin_us(50);
	}
	return NULL;
}

/* What this driver changed of the regulator put back: its enable first, then its mode and its set point. */
static inline const char * __attribute__((unused))
darwin_pmic_vreg_restore(struct darwin_pmic_vreg *p)
{
	const char *problem;
	uint8_t enable;

	if (!p->changed) {
		return NULL;
	}
	if ((problem = darwin_spmi_read(p->read, PMIC_VREG_ENABLE, &enable, 1)) != NULL ||
	    (problem = darwin_spmi_write(p->write, PMIC_VREG_ENABLE, (uint8_t)((enable & ~PMIC_VREG_ON) | p->was[3]))) != NULL ||
	    (problem = darwin_spmi_write(p->write, PMIC_VREG_MODE, p->was[2])) != NULL ||
	    (problem = darwin_spmi_write_bytes(p->write, PMIC_VREG_VSET_LB, p->was, 2)) != NULL) {
		return problem;
	}
	p->changed = false;
	return NULL;
}

#endif /* DARWIN_QCOM_VREG_H */
