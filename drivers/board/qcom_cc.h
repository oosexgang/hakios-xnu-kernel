/*
 * Qualcomm's clock controllers (GCC, GPUCC, DISPCC, CAMCC, VIDEOCC...): the four kinds of thing every
 * one of them is made of, switched the way Linux's drivers/clk/qcom switches them, and switched back.
 *
 *   branch     a clock's gate, a CBCR register: bit 0 on, bit 31 "it is in fact off" (clk-branch.c)
 *   voted      a branch several processors share: each sets its own bit in a vote register, the
 *              branch is off when nobody's bit is set; its CBCR still says whether it runs
 *   RCG        a root clock generator (clk-rcg2.c): a source and a divider, and an M/N counter for
 *              rates no divider makes; CMD_RCGR's bit 0 makes the hardware take CFG_RCGR's value
 *   GDSC       a power domain's switch (gdsc.c): bit 0 collapses it, bit 31 says it has power
 *   BCR        a block's reset: bit 0 holds it in reset
 *
 * Every driver that turned a part on had its own copy of these sequences (adreno.c, camera.c, the touch
 * drivers). Here they are once, against the same register model in the workbench, and each one that
 * writes writes into a journal: hakios_cc_undo() puts back what the journal says was there, last
 * first, which is how a driver leaves the hardware as it found it (Documentation/writing-a-driver.md).
 *
 * A clock that was on already is left alone and not journaled: it is somebody else's (the boot
 * loader's, the hypervisor's), and the undo does not take it away from them.
 *
 * The file that includes this one has rd() and wr() (board/mmio.h). A controller is mapped by its
 * driver and named here once:
 *
 *	static struct hakios_cc gcc = { .name = "gcc" };
 *	static struct hakios_cc_journal clocks;
 *
 *	gcc.base = ml_io_map(hakios_board()->clocks.gcc, 0x1f0000);
 *	if (!hakios_cc_branch_on(&clocks, &gcc, 0x71004, "gpu_cfg_ahb")) { ... }
 *	...
 *	hakios_cc_undo(&clocks);
 *
 * Register layouts: Linux drivers/clk/qcom/clk-branch.h, clk-rcg2.c, gdsc.c, reset.c. Which register is
 * which clock is a chip's: the SoC file or the driver says, never this file.
 */
#ifndef HAKIOS_QCOM_CC_H
#define HAKIOS_QCOM_CC_H

#include <stdbool.h>
#include <stdint.h>

#include "log.h"
#include "time.h"

/* a branch's control register */
#define CC_CBCR_ENABLE          (1u << 0)
#define CC_CBCR_HW_CTL          (1u << 1)       /* the hardware gates it when idle */
#define CC_CBCR_FORCE_MEM_CORE  (1u << 14)
#define CC_CBCR_FORCE_MEM_PERIPH (1u << 13)
#define CC_CBCR_WAKEUP(n)       ((uint32_t)(n) << 8)    /* [11:8] */
#define CC_CBCR_SLEEP(n)        ((uint32_t)(n) << 4)    /* [7:4] */
#define CC_CBCR_NOC_FSM_ON      (0x2u << 28)    /* [30:28]: what a branch with a bus behind it reports when on */
#define CC_CBCR_OFF             (1u << 31)

/* a root clock generator: CMD_RCGR at its offset, CFG_RCGR at +4, M, N, D at +8, +0xc, +0x10 */
#define CC_RCG_CMD_UPDATE       (1u << 0)
#define CC_RCG_CMD_ROOT_EN      (1u << 1)
#define CC_RCG_CMD_ROOT_OFF     (1u << 31)
#define CC_RCG_CFG              4
#define CC_RCG_M                8
#define CC_RCG_N                0xc
#define CC_RCG_D                0x10
#define CC_RCG_CFG_DIV_MASK     0x1fu           /* [4:0]: 2 * divider - 1; 0 is bypass */
#define CC_RCG_CFG_SRC_SHIFT    8
#define CC_RCG_CFG_SRC_MASK     (7u << 8)       /* [10:8] */
#define CC_RCG_CFG_MODE_MASK    (3u << 12)      /* [13:12]: 2 is dual edge, the M/N counter on */
#define CC_RCG_CFG_MODE_DUAL    (2u << 12)
#define CC_RCG_CFG_HW_CTL       (1u << 20)
#define CC_RCG_CFG_MASK         (CC_RCG_CFG_DIV_MASK | CC_RCG_CFG_SRC_MASK | CC_RCG_CFG_MODE_MASK)

/* a power domain's switch */
#define CC_GDSC_SW_COLLAPSE     (1u << 0)
#define CC_GDSC_HW_CTL          (1u << 1)
#define CC_GDSC_RETAIN_FF       (1u << 11)
#define CC_GDSC_EN_REST_WAIT(n) ((uint32_t)(n) << 20)   /* [23:20] */
#define CC_GDSC_EN_FEW_WAIT(n)  ((uint32_t)(n) << 16)   /* [19:16] */
#define CC_GDSC_CLK_DIS_WAIT(n) ((uint32_t)(n) << 12)   /* [15:12] */
#define CC_GDSC_WAITS_MASK      (0xfffu << 12)
#define CC_GDSC_PWR_ON          (1u << 31)

/* how long each kind may take before it is said not to work: Linux's own limits, widened a little */
#define CC_BRANCH_US            500             /* clk-branch.c: 200 tries of 1 us */
#define CC_RCG_US               500             /* clk-rcg2.c: 500 tries of 1 us */
#define CC_GDSC_US              500             /* gdsc.c: TIMEOUT_US 500 */

/* a clock controller: the driver maps it, this file only reads its base */
struct hakios_cc {
	const char *            name;           /* in what is said: "gcc", "camcc" */
	vm_offset_t             base;           /* 0: not mapped, nothing is touched */
	/*
	 * The driver's own write, when it has one: its list of the registers it may write, and what it reads
	 * back. `check' is what this write sets (a branch's enable, an RCG's fields, a domain's collapse bit; 0:
	 * nothing to read back). False: not written, or not kept, and said by the driver; the sequence stops
	 * there. NULL: wr(). The undo writes without it, and only where it has written.
	 */
	bool                    (*put)(const struct hakios_cc *cc, uint32_t offset, uint32_t value, uint32_t check,
	    const char *name);
};

#ifndef HAKIOS_CC_JOURNAL_SIZE
#define HAKIOS_CC_JOURNAL_SIZE  48
#endif

enum hakios_cc_kind {
	CC_KIND_BRANCH = 1,     /* written: the CBCR as it was; undone: its enable cleared again, no wait */
	CC_KIND_VOTE,           /* written: the vote register's bit; undone: cleared */
	CC_KIND_RCG,            /* written: CFG_RCGR and M/N/D as they were; undone: put back (M/N/D if set) and updated */
	CC_KIND_GDSC,           /* written: the GDSCR as it was; undone: collapsed again, and waited for */
	CC_KIND_REG,            /* a register of the controller's otherwise: put back */
};

/* one thing written, and what was there before */
struct hakios_cc_entry {
	const struct hakios_cc *cc;
	const char *            name;
	uint32_t                offset, was;
	uint32_t                bit;            /* a vote's bit; an RCG's M/N mask, 0 when its M/N/D were not written */
	uint32_t                mnd[3];         /* an RCG's M, N, D as they were */
	uint8_t                 kind;           /* enum hakios_cc_kind */
};

/* What a driver changed, to be put back. Kept by the driver, one for all of its controllers. */
struct hakios_cc_journal {
	unsigned                count;
	bool                    full;           /* something was not journaled: said once, the undo then incomplete */
	struct hakios_cc_entry  entry[HAKIOS_CC_JOURNAL_SIZE];
};

static inline bool __attribute__((unused))
hakios_cc_mapped(const struct hakios_cc *cc, const char *name)
{
	if (cc == NULL || cc->base == 0) {
		hakios_say("cc: %s: its clock controller is not mapped; nothing done\n", name);
		return false;
	}
	return true;
}

/* one write of a sequence: through the driver's own write when it has one */
static inline bool
hakios_cc_write(const struct hakios_cc *cc, uint32_t offset, uint32_t value, uint32_t check, const char *name)
{
	if (cc->put != NULL) {
		return cc->put(cc, offset, value, check, name);
	}
	wr(cc->base + offset, value);
	return true;
}

/* poll a register until (value & mask) == want, `us` microseconds at most */
static inline bool __attribute__((unused))
hakios_cc_wait(const struct hakios_cc *cc, uint32_t offset, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t waited = 0;; waited++) {
		if ((rd(cc->base + offset) & mask) == want) {
			return true;
		}
		if (waited >= us) {
			return false;
		}
		spin_us(1);
	}
}

static inline struct hakios_cc_entry *
hakios_cc_note(struct hakios_cc_journal *j, const struct hakios_cc *cc, const char *name, uint8_t kind, uint32_t offset,
    uint32_t was)
{
	if (j == NULL) {
		return NULL;
	}
	if (j->count >= HAKIOS_CC_JOURNAL_SIZE) {
		if (!j->full) {
			hakios_say("cc: the journal is full at %s %s: what follows is not put back\n", cc->name, name);
		}
		j->full = true;
		return NULL;
	}
	j->entry[j->count].cc = cc;
	j->entry[j->count].name = name;
	j->entry[j->count].kind = kind;
	j->entry[j->count].offset = offset;
	j->entry[j->count].was = was;
	j->entry[j->count].bit = 0;
	return &j->entry[j->count++];
}

/*
 * A branch on, and waited for until it runs. Already on: nothing written, true. A branch whose
 * halt bit is not to be believed (Linux's BRANCH_HALT_SKIP: some that the hardware gates
 * itself) is waited for not at all: `check` false.
 */
static inline bool __attribute__((unused))
hakios_cc_branch_on_checked(struct hakios_cc_journal *j, const struct hakios_cc *cc, uint32_t cbcr, const char *name,
    bool check)
{
	uint32_t was;

	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	was = rd(cc->base + cbcr);
	if (was & CC_CBCR_ENABLE) {
		return true;
	}
	hakios_cc_note(j, cc, name, CC_KIND_BRANCH, cbcr, was);
	if (!hakios_cc_write(cc, cbcr, was | CC_CBCR_ENABLE, CC_CBCR_ENABLE, name)) {
		return false;
	}
	if (check && !hakios_cc_wait(cc, cbcr, CC_CBCR_OFF, 0, CC_BRANCH_US)) {
		hakios_say("cc: %s %s (%#x) does not come on: %#x\n", cc->name, name, cbcr, rd(cc->base + cbcr));
		return false;
	}
	return true;
}

static inline bool __attribute__((unused))
hakios_cc_branch_on(struct hakios_cc_journal *j, const struct hakios_cc *cc, uint32_t cbcr, const char *name)
{
	return hakios_cc_branch_on_checked(j, cc, cbcr, name, true);
}

/* A branch off, now and not through the journal; waited for until it stops (a branch the hardware
 * keeps on for another voter is said, not an error) */
static inline bool __attribute__((unused))
hakios_cc_branch_off(const struct hakios_cc *cc, uint32_t cbcr, const char *name)
{
	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	if (!hakios_cc_write(cc, cbcr, rd(cc->base + cbcr) & ~CC_CBCR_ENABLE, 0, name)) {
		return false;
	}
	if (!hakios_cc_wait(cc, cbcr, CC_CBCR_OFF, CC_CBCR_OFF, CC_BRANCH_US)) {
		hakios_say("cc: %s %s (%#x) still runs (another voter): %#x\n", cc->name, name, cbcr, rd(cc->base + cbcr));
		return false;
	}
	return true;
}

/* whether a branch runs: on, and not reporting itself off */
static inline bool __attribute__((unused))
hakios_cc_branch_running(const struct hakios_cc *cc, uint32_t cbcr)
{
	return cc != NULL && cc->base != 0 && !(rd(cc->base + cbcr) & CC_CBCR_OFF);
}

/*
 * Whether a CBCR's value says its branch can be used: running, or gated by the hardware (HW_CTL), which stops it
 * while nothing uses it, and then its halt bit says nothing (clk-branch.c skips the check: a QUP wrapper's S AHB
 * clock reads 0x8000000a while idle)
 */
static inline bool __attribute__((unused))
hakios_cc_cbcr_ready(uint32_t cbcr)
{
	return !(cbcr & CC_CBCR_OFF) || (cbcr & CC_CBCR_HW_CTL);
}

/*
 * A shared branch: this processor's vote (bit `bit` of the register at `vote`), then the wait for the
 * branch itself (its CBCR at `cbcr`; 0: none to wait on). A vote already cast is left alone.
 */
static inline bool __attribute__((unused))
hakios_cc_vote_on(struct hakios_cc_journal *j, const struct hakios_cc *cc, uint32_t vote, unsigned bit, uint32_t cbcr,
    const char *name)
{
	uint32_t was;

	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	if (bit > 31) {
		hakios_say("cc: %s %s: no bit %u in a vote register\n", cc->name, name, bit);
		return false;
	}
	was = rd(cc->base + vote);
	if (!(was & 1u << bit)) {
		struct hakios_cc_entry *e = hakios_cc_note(j, cc, name, CC_KIND_VOTE, vote, was);

		if (e != NULL) {
			e->bit = 1u << bit;
		}
		if (!hakios_cc_write(cc, vote, was | 1u << bit, 1u << bit, name)) {
			return false;
		}
	}
	if (cbcr != 0 && !hakios_cc_wait(cc, cbcr, CC_CBCR_OFF, 0, CC_BRANCH_US)) {
		hakios_say("cc: %s %s (vote %#x bit %u) does not come on: %#x\n", cc->name, name, vote, bit, rd(cc->base + cbcr));
		return false;
	}
	return true;
}

/*
 * Several votes in one register cast in one write, as the drivers of the serial engines cast them (the register
 * written with them added even when all are cast already), and not waited for: the driver waits for the branches
 * it needs. The bits that were not cast are journaled as one entry -- one with the entry before it, when that is
 * a vote in the same register: votes cast in steps go back in one write.
 */
static inline bool __attribute__((unused))
hakios_cc_votes_on(struct hakios_cc_journal *j, const struct hakios_cc *cc, uint32_t vote, uint32_t mask, const char *name)
{
	uint32_t was;

	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	was = rd(cc->base + vote);
	if (mask & ~was) {
		struct hakios_cc_entry *last = j != NULL && j->count > 0 ? &j->entry[j->count - 1] : NULL;

		if (last != NULL && last->kind == CC_KIND_VOTE && last->cc == cc && last->offset == vote) {
			last->bit |= mask & ~was;
		} else {
			struct hakios_cc_entry *e = hakios_cc_note(j, cc, name, CC_KIND_VOTE, vote, was);

			if (e != NULL) {
				e->bit = mask & ~was;
			}
		}
	}
	return hakios_cc_write(cc, vote, was | mask, mask, name);
}

/* An RCG's configuration: which of its parents, the divider in halves (2: divide by 1; 0: bypass), and
 * M/N (n 0: none) */
struct hakios_cc_rcg {
	unsigned        source;         /* the parent's number in CFG_RCGR's field, which is the chip's */
	unsigned        halves;         /* 2 * the divider; 1 to 32 */
	uint32_t        m, n;           /* the M/N counter: rate * m / n; n 0 or m == n: off */
};

/* CFG_RCGR's divider field for a divider of `halves` halves: halves - 1 (Linux keeps it so, as pre_div) */
static inline uint32_t
hakios_cc_rcg_div_field(unsigned halves)
{
	return halves <= 1 ? 0 : (uint32_t)(halves - 1) & CC_RCG_CFG_DIV_MASK;
}

/* The rate an RCG makes of its parent's, in kHz (0: a configuration it cannot have) */
static inline uint32_t __attribute__((unused))
hakios_cc_rcg_khz(uint32_t parent_khz, const struct hakios_cc_rcg *c)
{
	uint64_t khz = (uint64_t)parent_khz * 2;

	if (c->halves > 32) {
		return 0;
	}
	khz /= c->halves <= 1 ? 2 : c->halves;
	if (c->n != 0 && c->m != c->n) {
		if (c->m == 0 || c->m > c->n) {
			return 0;
		}
		khz = khz * c->m / c->n;
	}
	return (uint32_t)khz;
}

/*
 * The configuration of an RCG that makes `want_khz` of a parent at `parent_khz`, by a divider alone
 * when one does it exactly; false when none does (an M/N counter is the driver's to choose: its
 * width is the RCG's).
 */
static inline bool __attribute__((unused))
hakios_cc_rcg_plan(uint32_t parent_khz, uint32_t want_khz, unsigned source, struct hakios_cc_rcg *c)
{
	uint64_t halves;

	if (want_khz == 0 || parent_khz < want_khz) {
		return false;
	}
	halves = (uint64_t)parent_khz * 2 / want_khz;
	if (halves < 2 || halves > 32 || halves * want_khz != (uint64_t)parent_khz * 2) {
		return false;
	}
	c->source = source;
	c->halves = (unsigned)halves;
	c->m = c->n = 0;
	return true;
}

/*
 * An RCG set: CFG_RCGR (and M, N, D with a counter), then the update, waited for. M/N as clk-rcg2.c
 * writes them: M as m, N as ~(n - m), D as ~n (a 50% duty cycle); `width` the counter's bits (8 or 16).
 */
static inline bool __attribute__((unused))
hakios_cc_rcg_set(struct hakios_cc_journal *j, const struct hakios_cc *cc, uint32_t cmd, const struct hakios_cc_rcg *c,
    unsigned width, const char *name)
{
	uint32_t cfg, was, mask = width >= 32 ? ~0u : (1u << width) - 1;
	bool mnd = c->n != 0 && c->m != c->n;
	struct hakios_cc_entry *e;

	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	if (c->source > 7 || c->halves > 32 || (mnd && (c->m == 0 || c->m > c->n || c->n > mask))) {
		hakios_say("cc: %s %s: a configuration no RCG has (source %u, %u halves, m %u n %u)\n", cc->name, name, c->source,
		    c->halves, c->m, c->n);
		return false;
	}
	was = rd(cc->base + cmd + CC_RCG_CFG);
	e = hakios_cc_note(j, cc, name, CC_KIND_RCG, cmd, was);
	if (e != NULL) {
		e->mnd[0] = rd(cc->base + cmd + CC_RCG_M);
		e->mnd[1] = rd(cc->base + cmd + CC_RCG_N);
		e->mnd[2] = rd(cc->base + cmd + CC_RCG_D);
		e->bit = mnd ? mask : 0;
	}
	if (mnd && (!hakios_cc_write(cc, cmd + CC_RCG_M, (rd(cc->base + cmd + CC_RCG_M) & ~mask) | (c->m & mask), mask, name) ||
	    !hakios_cc_write(cc, cmd + CC_RCG_N, (rd(cc->base + cmd + CC_RCG_N) & ~mask) | (~(c->n - c->m) & mask), mask, name) ||
	    !hakios_cc_write(cc, cmd + CC_RCG_D, (rd(cc->base + cmd + CC_RCG_D) & ~mask) | (~c->n & mask), mask, name))) {
		return false;
	}
	cfg = (was & ~CC_RCG_CFG_MASK) | hakios_cc_rcg_div_field(c->halves) | (uint32_t)c->source << CC_RCG_CFG_SRC_SHIFT |
	    (mnd ? CC_RCG_CFG_MODE_DUAL : 0);
	if (!hakios_cc_write(cc, cmd + CC_RCG_CFG, cfg, CC_RCG_CFG_MASK, name) ||
	    !hakios_cc_write(cc, cmd, rd(cc->base + cmd) | CC_RCG_CMD_UPDATE, 0, name)) {
		return false;
	}
	if (!hakios_cc_wait(cc, cmd, CC_RCG_CMD_UPDATE, 0, CC_RCG_US)) {
		hakios_say("cc: %s %s (%#x) does not take its configuration: cmd %#x cfg %#x\n", cc->name, name, cmd,
		    rd(cc->base + cmd), rd(cc->base + cmd + CC_RCG_CFG));
		return false;
	}
	return true;
}

/* What an RCG is set to now (its M/N with `width` bits), and the rate that makes of `parent_khz` */
static inline uint32_t __attribute__((unused))
hakios_cc_rcg_get(const struct hakios_cc *cc, uint32_t cmd, unsigned width, uint32_t parent_khz, struct hakios_cc_rcg *c)
{
	uint32_t cfg = rd(cc->base + cmd + CC_RCG_CFG), mask = width >= 32 ? ~0u : (1u << width) - 1;
	uint32_t div = cfg & CC_RCG_CFG_DIV_MASK;

	c->source = (cfg & CC_RCG_CFG_SRC_MASK) >> CC_RCG_CFG_SRC_SHIFT;
	c->halves = div == 0 ? 2 : div + 1;
	c->m = c->n = 0;
	if ((cfg & CC_RCG_CFG_MODE_MASK) == CC_RCG_CFG_MODE_DUAL) {
		c->m = rd(cc->base + cmd + CC_RCG_M) & mask;
		c->n = ((~rd(cc->base + cmd + CC_RCG_N) & mask) + c->m) & mask;
	}
	return hakios_cc_rcg_khz(parent_khz, c);
}

/*
 * A power domain on: its collapse bit cleared, and the wait for its power. On already (not collapsed,
 * and powered): nothing written. Under the hardware's control (HW_CTL): said, left alone.
 */
static inline bool __attribute__((unused))
hakios_cc_gdsc_on(struct hakios_cc_journal *j, const struct hakios_cc *cc, uint32_t gdscr, const char *name)
{
	uint32_t was;

	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	was = rd(cc->base + gdscr);
	if (!(was & CC_GDSC_SW_COLLAPSE) && (was & CC_GDSC_PWR_ON)) {
		return true;
	}
	if (was & CC_GDSC_HW_CTL) {
		hakios_say("cc: %s %s (%#x) is the hardware's to switch (%#x); left alone\n", cc->name, name, gdscr, was);
		return false;
	}
	hakios_cc_note(j, cc, name, CC_KIND_GDSC, gdscr, was);
	if (!hakios_cc_write(cc, gdscr, was & ~CC_GDSC_SW_COLLAPSE, CC_GDSC_SW_COLLAPSE, name)) {
		return false;
	}
	if (!hakios_cc_wait(cc, gdscr, CC_GDSC_PWR_ON, CC_GDSC_PWR_ON, CC_GDSC_US)) {
		hakios_say("cc: %s %s (%#x) does not come on: %#x\n", cc->name, name, gdscr, rd(cc->base + gdscr));
		return false;
	}
	/* gdsc.c: the domain's memories and flops need 1 us more once it reports power */
	spin_us(1);
	return true;
}

/* A power domain collapsed, now, and waited for */
static inline bool __attribute__((unused))
hakios_cc_gdsc_off(const struct hakios_cc *cc, uint32_t gdscr, const char *name)
{
	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	if (!hakios_cc_write(cc, gdscr, rd(cc->base + gdscr) | CC_GDSC_SW_COLLAPSE, 0, name)) {
		return false;
	}
	if (!hakios_cc_wait(cc, gdscr, CC_GDSC_PWR_ON, 0, CC_GDSC_US)) {
		hakios_say("cc: %s %s (%#x) does not go off: %#x\n", cc->name, name, gdscr, rd(cc->base + gdscr));
		return false;
	}
	return true;
}

/* A block reset: held for `us` microseconds, then let go (reset.c: assert, udelay(1), deassert) */
static inline bool __attribute__((unused))
hakios_cc_bcr_pulse(const struct hakios_cc *cc, uint32_t bcr, uint32_t us, const char *name)
{
	uint32_t was;

	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	was = rd(cc->base + bcr);
	if (!hakios_cc_write(cc, bcr, was | 1u, 0, name)) {
		return false;
	}
	spin_us(us == 0 ? 1 : us);
	return hakios_cc_write(cc, bcr, was & ~1u, 0, name);
}

/* Any other register of a controller, journaled (a PLL's, a divider's); read back whole by the driver's own write */
static inline bool __attribute__((unused))
hakios_cc_put(struct hakios_cc_journal *j, const struct hakios_cc *cc, uint32_t offset, uint32_t value, const char *name)
{
	if (!hakios_cc_mapped(cc, name)) {
		return false;
	}
	hakios_cc_note(j, cc, name, CC_KIND_REG, offset, rd(cc->base + offset));
	return hakios_cc_write(cc, offset, value, ~0u, name);
}

/*
 * Everything the journal holds put back, last first: branches off again, votes withdrawn, RCGs to
 * their configuration (and updated), power domains collapsed again. Only what was changed is written:
 * a branch's enable is cleared in what the CBCR holds now (its status bits are the hardware's, not the
 * value read before), an RCG's M, N and D go back only when they were set. Nothing here sleeps or says
 * anything, so a driver's quiesce on the way back to the loader may call it. Returns how many did not
 * come back as they were.
 */
static inline unsigned __attribute__((unused))
hakios_cc_undo(struct hakios_cc_journal *j)
{
	unsigned failed = 0;

	if (j == NULL) {
		return 0;
	}
	while (j->count > 0) {
		struct hakios_cc_entry *e = &j->entry[--j->count];
		const struct hakios_cc *cc = e->cc;

		if (cc == NULL || cc->base == 0) {
			continue;
		}
		switch (e->kind) {
		case CC_KIND_BRANCH:
			wr(cc->base + e->offset, rd(cc->base + e->offset) & ~CC_CBCR_ENABLE);
			break;
		case CC_KIND_VOTE:
			wr(cc->base + e->offset, rd(cc->base + e->offset) & ~e->bit);
			break;
		case CC_KIND_RCG:
			if (e->bit != 0) {
				wr(cc->base + e->offset + CC_RCG_M, e->mnd[0]);
				wr(cc->base + e->offset + CC_RCG_N, e->mnd[1]);
				wr(cc->base + e->offset + CC_RCG_D, e->mnd[2]);
			}
			wr(cc->base + e->offset + CC_RCG_CFG, e->was);
			wr(cc->base + e->offset, rd(cc->base + e->offset) | CC_RCG_CMD_UPDATE);
			failed += !hakios_cc_wait(cc, e->offset, CC_RCG_CMD_UPDATE, 0, CC_RCG_US);
			break;
		case CC_KIND_GDSC:
			wr(cc->base + e->offset, e->was);
			if (e->was & CC_GDSC_SW_COLLAPSE) {
				failed += !hakios_cc_wait(cc, e->offset, CC_GDSC_PWR_ON, 0, CC_GDSC_US);
			}
			break;
		default:
			wr(cc->base + e->offset, e->was);
			break;
		}
	}
	j->full = false;
	return failed;
}

#endif /* HAKIOS_QCOM_CC_H */
