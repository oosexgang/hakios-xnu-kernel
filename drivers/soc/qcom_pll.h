/*
 * Qualcomm's alpha PLLs: the phase-locked loops inside every clock controller (GCC's GPLLs, camcc's,
 * dispcc's, gpucc's, videocc's), which multiply the crystal into the rates the RCGs divide. A rate is
 * the parent's (the crystal's, 19.2 MHz) times L, plus a fraction of it, alpha / 2^bits.
 *
 * The kinds there are, each with its own layout and its own way on and off (Linux
 * drivers/clk/qcom/clk-alpha-pll.c, whose names they keep):
 *
 *   default    the oldest: bypass, reset and output bits in MODE, a 40-bit alpha (GPLLs of older GCCs)
 *   Fabia      an operating mode register (standby, run) and a 16-bit fraction at FRAC (SDM845's)
 *   Trion      the Fabia's successor; Lucid has the same layout and is switched the same way (SM8150 to
 *              SM7325)
 *   Lucid 5LPE the Lucid of SM8350 and SM8450's first controllers: votes in USER_CTL rather than MODE
 *   Lucid EVO  and OLE: the layout moved again, the calibration in the L register's upper half
 *              (SM8450, SM8550 and after)
 *   Zonda      a high-frequency PLL that may wait for a frequency lock instead (camcc's PLL2, SM8250's
 *              video PLLs)
 *
 * What is here: the configuration written as Linux's clk_*_pll_configure() writes it, the PLL started
 * as its enable writes it and waited for until it locks, stopped as its disable does, and the rate read
 * back from the registers. A PLL shared with other processors (in the "FSM" voting mode: MODE bit 20,
 * or USER_CTL's vote bit on Lucid 5LPE and EVO) is not started by hand: this processor's vote is cast
 * in the controller's vote register, which its caller names.
 *
 * Every write goes into the qcom_cc.h journal (darwin_cc_put()), so darwin_cc_undo() takes a PLL back
 * down in the order it came up: its outputs first, then its run mode, its reset, its configuration. A
 * write that changes nothing is not made and not journaled, as Linux's regmap_update_bits() does not
 * make it. A PLL that runs already is somebody else's: its configuration is refused, and an enable of
 * it does nothing.
 *
 * The file that includes this one has rd() and wr() (board/mmio.h), as for qcom_cc.h. Which PLL is
 * where, of which kind and with which configuration is the chip's (Linux's camcc-CODENAME.c and its
 * kind: cam_cc_pll0_config), and comes from the SoC file or the driver, never from this file:
 *
 *	static struct darwin_cc camcc = { .name = "camcc" };
 *	static struct darwin_pll pll0 = { .cc = &camcc, .offset = 0x0, .type = DARWIN_PLL_LUCID, .name = "pll0" };
 *	static const struct darwin_pll_config pll0_config = { .l = 0x3e, .alpha = 0x8000, ... };
 *
 *	if (!darwin_pll_configure(&clocks, &pll0, &pll0_config) || !darwin_pll_enable(&clocks, &pll0)) { ... }
 *	say("pll0 at %u kHz\n", darwin_pll_khz(&pll0, 19200));
 *	...
 *	darwin_cc_undo(&clocks);
 */
#ifndef DARWIN_QCOM_PLL_H
#define DARWIN_QCOM_PLL_H

#include "qcom_cc.h"

enum darwin_pll_type {
	DARWIN_PLL_DEFAULT,
	DARWIN_PLL_FABIA,
	DARWIN_PLL_TRION,
	DARWIN_PLL_LUCID,               /* Trion's layout and sequences */
	DARWIN_PLL_LUCID_5LPE,
	DARWIN_PLL_LUCID_EVO,
	DARWIN_PLL_LUCID_OLE,
	DARWIN_PLL_ZONDA,
	DARWIN_PLL_TYPES
};

/* MODE, at the PLL's own offset, in every kind */
#define PLL_MODE                0x00
#define PLL_OUTCTRL             (1u << 0)
#define PLL_BYPASSNL            (1u << 1)
#define PLL_RESET_N             (1u << 2)
#define PLL_VOTE_FSM_ENA        (1u << 20)      /* the PLL follows its voters, not these bits */
#define PLL_UPDATE              (1u << 22)
#define PLL_UPDATE_BYPASS       (1u << 23)
#define PLL_FREQ_LOCK_DET       (1u << 29)      /* Zonda: locked in frequency (in CFA, see below) */
#define PLL_ACTIVE_FLAG         (1u << 30)      /* a voted PLL: it runs for its voters */
#define PLL_LOCK_DET            (1u << 31)

/* OPMODE, of all but the default kind */
#define PLL_STANDBY             0
#define PLL_RUN                 1

/* USER_CTL */
#define PLL_OUT_MASK            0x7u            /* the main, even and odd outputs */
#define PLL_ZONDA_OUT_MASK      0xfu
#define PLL_ALPHA_EN            (1u << 24)      /* the default kind: the fraction is used */
#define PLL_5LPE_VOTE_RUN       (1u << 21)      /* Lucid 5LPE: in the voting mode */
#define PLL_EVO_VOTE_RUN        (1u << 25)      /* Lucid EVO and OLE: in the voting mode */
#define PLL_POST_DIV_SHIFT      8               /* where the even output's divider is; the odd's 4 bits higher */

#define PLL_ZONDA_STAY_IN_CFA   (1u << 16)      /* TEST_CTL: the Zonda locks in frequency, not in phase */
#define PLL_TRION_CAL_L         0x44            /* the calibration L Linux writes (TRION_PLL_CAL_VAL) */
#define PLL_EVO_CAL_L_SHIFT     16
#define PLL_OLE_RINGOSC_SHIFT   24

/* how long a PLL may take to lock: Linux's wait_for_pll() tries 200 times 1 us; widened as qcom_cc.h does */
#ifndef PLL_LOCK_US
#define PLL_LOCK_US             500
#endif

/* Where each register is, from the PLL's offset; 0: the kind has none (MODE is at 0 in all of them) */
struct darwin_pll_layout {
	uint8_t l, cal_l, alpha, alpha_u, user, user_u, user_u1, config, config_u, config_u1;
	uint8_t test, test_u, test_u1, test_u2, status, opmode;
	uint8_t alpha_bits;             /* how wide the fraction is: 40 (read as its top 32) or 16 */
};

/* clk-alpha-pll.c's clk_alpha_pll_regs[] */
static const struct darwin_pll_layout darwin_pll_layouts[DARWIN_PLL_TYPES] = {
	[DARWIN_PLL_DEFAULT] = { .l = 0x04, .alpha = 0x08, .alpha_u = 0x0c, .user = 0x10, .user_u = 0x14, .config = 0x18,
		                 .test = 0x1c, .test_u = 0x20, .status = 0x24, .alpha_bits = 40 },
	[DARWIN_PLL_FABIA] = { .l = 0x04, .user = 0x0c, .user_u = 0x10, .config = 0x14, .config_u = 0x18, .test = 0x1c,
		               .test_u = 0x20, .status = 0x24, .opmode = 0x2c, .alpha = 0x38 /* FRAC */, .alpha_bits = 16 },
	[DARWIN_PLL_TRION] = { .l = 0x04, .cal_l = 0x08, .user = 0x0c, .user_u = 0x10, .user_u1 = 0x14, .config = 0x18,
		               .config_u = 0x1c, .config_u1 = 0x20, .test = 0x24, .test_u = 0x28, .test_u1 = 0x2c, .status = 0x30,
		               .opmode = 0x38, .alpha = 0x40, .alpha_bits = 16 },
	[DARWIN_PLL_LUCID] = { .l = 0x04, .cal_l = 0x08, .user = 0x0c, .user_u = 0x10, .user_u1 = 0x14, .config = 0x18,
		               .config_u = 0x1c, .config_u1 = 0x20, .test = 0x24, .test_u = 0x28, .test_u1 = 0x2c, .status = 0x30,
		               .opmode = 0x38, .alpha = 0x40, .alpha_bits = 16 },
	[DARWIN_PLL_LUCID_5LPE] = { .l = 0x04, .cal_l = 0x08, .user = 0x0c, .user_u = 0x10, .user_u1 = 0x14, .config = 0x18,
		                    .config_u = 0x1c, .config_u1 = 0x20, .test = 0x24, .test_u = 0x28, .test_u1 = 0x2c,
		                    .status = 0x30, .opmode = 0x38, .alpha = 0x40, .alpha_bits = 16 },
	[DARWIN_PLL_LUCID_EVO] = { .opmode = 0x04, .status = 0x0c, .l = 0x10, .alpha = 0x14, .user = 0x18, .user_u = 0x1c,
		                   .config = 0x20, .config_u = 0x24, .config_u1 = 0x28, .test = 0x2c, .test_u = 0x30,
		                   .test_u1 = 0x34, .alpha_bits = 16 },
	[DARWIN_PLL_LUCID_OLE] = { .opmode = 0x04, .status = 0x0c, .l = 0x10, .alpha = 0x14, .user = 0x18, .user_u = 0x1c,
		                   .config = 0x20, .config_u = 0x24, .config_u1 = 0x28, .test = 0x2c, .test_u = 0x30,
		                   .test_u1 = 0x34, .test_u2 = 0x38, .alpha_bits = 16 },
	[DARWIN_PLL_ZONDA] = { .l = 0x04, .alpha = 0x08, .user = 0x0c, .config = 0x10, .config_u = 0x14, .config_u1 = 0x18,
		               .test = 0x1c, .test_u = 0x20, .test_u1 = 0x24, .opmode = 0x28, .status = 0x38, .alpha_bits = 16 },
};

static const char *const darwin_pll_type_names[DARWIN_PLL_TYPES] = {
	"default", "Fabia", "Trion", "Lucid", "Lucid 5LPE", "Lucid EVO", "Lucid OLE", "Zonda",
};

/* one PLL of a controller */
struct darwin_pll {
	const struct darwin_cc *cc;
	uint32_t                offset;         /* where its MODE register is in the controller */
	uint8_t                 type;           /* enum darwin_pll_type */
	const char *            name;           /* in what is said: "pll0", "gpll4" */
	/* a PLL in the voting mode: the controller's vote register and this processor's bit in it (0, 0: none) */
	uint32_t                vote;
	uint8_t                 vote_bit;
};

/*
 * A configuration, as Linux's struct alpha_pll_config has it. A value that is 0 is not written (Linux's
 * clk_alpha_pll_write_config()), but L, and for the default kind the fraction and CONFIG_CTL, which are
 * written whatever they are. Of the default kind, USER_CTL is changed only in `user_ctl_mask' (0: all
 * of it, if user_ctl is not 0).
 */
struct darwin_pll_config {
	uint32_t        l, alpha, alpha_hi;
	uint32_t        cal_l, cal_l_ringosc;   /* Trion, Lucid, EVO, OLE: 0 is Linux's 0x44 */
	uint32_t        config_ctl, config_ctl_hi, config_ctl_hi1;
	uint32_t        user_ctl, user_ctl_hi, user_ctl_hi1, user_ctl_mask;
	uint32_t        test_ctl, test_ctl_hi, test_ctl_hi1, test_ctl_hi2;
};

static inline const struct darwin_pll_layout *
darwin_pll_layout(const struct darwin_pll *pll)
{
	return &darwin_pll_layouts[pll->type < DARWIN_PLL_TYPES ? pll->type : DARWIN_PLL_DEFAULT];
}

static inline uint32_t
darwin_pll_rd(const struct darwin_pll *pll, uint32_t reg)
{
	return rd(pll->cc->base + pll->offset + reg);
}

/* A register of the PLL changed in `mask' to `value', journaled; not written when that changes nothing */
static inline void
darwin_pll_update(struct darwin_cc_journal *j, const struct darwin_pll *pll, uint32_t reg, uint32_t mask, uint32_t value)
{
	uint32_t was = darwin_pll_rd(pll, reg), now = (was & ~mask) | (value & mask);

	if (now != was) {
		darwin_cc_put(j, pll->cc, pll->offset + reg, now, pll->name);
	}
}

static inline void
darwin_pll_write(struct darwin_cc_journal *j, const struct darwin_pll *pll, uint32_t reg, uint32_t value)
{
	darwin_pll_update(j, pll, reg, ~0u, value);
}

/* ... and as clk_alpha_pll_write_config() writes: only a value that is not 0, and only where the kind has the register */
static inline void
darwin_pll_write_config(struct darwin_cc_journal *j, const struct darwin_pll *pll, uint32_t reg, uint32_t value)
{
	if (reg != 0 && value != 0) {
		darwin_pll_write(j, pll, reg, value);
	}
}

/* Whether the PLL was given an offset the controller is mapped for and a kind that exists; said if not */
static inline bool __attribute__((unused))
darwin_pll_usable(const struct darwin_pll *pll)
{
	if (pll == NULL || !darwin_cc_mapped(pll->cc, pll != NULL ? pll->name : "a PLL")) {
		return false;
	}
	if (pll->type >= DARWIN_PLL_TYPES) {
		darwin_say("pll: %s %s: no PLL of kind %u\n", pll->cc->name, pll->name, pll->type);
		return false;
	}
	return true;
}

/* Whether the PLL is in the voting mode: started by its voters, not by MODE */
static inline bool __attribute__((unused))
darwin_pll_voted(const struct darwin_pll *pll)
{
	switch (pll->type) {
	case DARWIN_PLL_LUCID_5LPE:
		return (darwin_pll_rd(pll, darwin_pll_layout(pll)->user) & PLL_5LPE_VOTE_RUN) != 0;
	case DARWIN_PLL_LUCID_EVO:
	case DARWIN_PLL_LUCID_OLE:
		return (darwin_pll_rd(pll, darwin_pll_layout(pll)->user) & PLL_EVO_VOTE_RUN) != 0;
	default:
		return (darwin_pll_rd(pll, PLL_MODE) & PLL_VOTE_FSM_ENA) != 0;
	}
}

/*
 * Whether the PLL runs with its outputs on (Linux's is_enabled): the default kind locked and its output
 * on; the others in their run mode and their output on (trion_pll_is_enabled()). A PLL that is not mapped
 * does not run.
 */
static inline bool __attribute__((unused))
darwin_pll_running(const struct darwin_pll *pll)
{
	uint32_t mode;

	if (pll == NULL || pll->cc == NULL || pll->cc->base == 0 || pll->type >= DARWIN_PLL_TYPES) {
		return false;
	}
	mode = darwin_pll_rd(pll, PLL_MODE);
	if (pll->type == DARWIN_PLL_DEFAULT) {
		return (mode & (PLL_OUTCTRL | PLL_LOCK_DET)) == (PLL_OUTCTRL | PLL_LOCK_DET);
	}
	return (mode & PLL_OUTCTRL) && (darwin_pll_rd(pll, darwin_pll_layout(pll)->opmode) & PLL_RUN);
}

/* Wait until MODE has `bit' (lock, frequency lock, active); said, and false, when it does not come */
static inline bool
darwin_pll_wait(const struct darwin_pll *pll, uint32_t bit, const char *what)
{
	if (darwin_cc_wait(pll->cc, pll->offset + PLL_MODE, bit, bit, PLL_LOCK_US)) {
		return true;
	}
	darwin_say("pll: %s %s (%s, at %#x) does not %s: mode %#x\n", pll->cc->name, pll->name, darwin_pll_type_names[pll->type],
	    pll->offset, what, darwin_pll_rd(pll, PLL_MODE));
	return false;
}

/*
 * The PLL's configuration written, as Linux's configure for its kind writes it, and the PLL left
 * stopped and ready: of the kinds with a run mode, out of reset in standby with its outputs off.
 * Refused, with nothing written, for a PLL that runs (somebody else's: the RCGs fed from it would stop)
 * or one in the voting mode (its configuration is its voters').
 */
static inline bool __attribute__((unused))
darwin_pll_configure(struct darwin_cc_journal *j, const struct darwin_pll *pll, const struct darwin_pll_config *c)
{
	const struct darwin_pll_layout *l;
	uint32_t cal;

	if (!darwin_pll_usable(pll)) {
		return false;
	}
	l = darwin_pll_layout(pll);
	if (darwin_pll_running(pll) || darwin_pll_voted(pll)) {
		darwin_say("pll: %s %s runs already or is voted for (mode %#x): somebody else's, its configuration left alone\n",
		    pll->cc->name, pll->name, darwin_pll_rd(pll, PLL_MODE));
		return false;
	}
	cal = c->cal_l != 0 ? c->cal_l : PLL_TRION_CAL_L;
	switch (pll->type) {
	case DARWIN_PLL_DEFAULT:
		/* clk_alpha_pll_configure() */
		darwin_pll_write(j, pll, l->l, c->l);
		darwin_pll_write(j, pll, l->alpha, c->alpha);
		darwin_pll_write(j, pll, l->alpha_u, c->alpha_hi);
		darwin_pll_write(j, pll, l->config, c->config_ctl);
		if (c->user_ctl_mask != 0) {
			darwin_pll_update(j, pll, l->user, c->user_ctl_mask, c->user_ctl);
		} else {
			darwin_pll_write_config(j, pll, l->user, c->user_ctl);
		}
		darwin_pll_write_config(j, pll, l->user_u, c->user_ctl_hi);
		darwin_pll_write_config(j, pll, l->test, c->test_ctl);
		darwin_pll_write_config(j, pll, l->test_u, c->test_ctl_hi);
		return true;
	case DARWIN_PLL_FABIA:
		/* clk_fabia_pll_configure(): then out of reset, its update taken at once */
		darwin_pll_write(j, pll, l->l, c->l);
		darwin_pll_write_config(j, pll, l->alpha, c->alpha);
		darwin_pll_write_config(j, pll, l->config, c->config_ctl);
		darwin_pll_write_config(j, pll, l->config_u, c->config_ctl_hi);
		darwin_pll_write_config(j, pll, l->user, c->user_ctl);
		darwin_pll_write_config(j, pll, l->user_u, c->user_ctl_hi);
		darwin_pll_write_config(j, pll, l->test, c->test_ctl);
		darwin_pll_write_config(j, pll, l->test_u, c->test_ctl_hi);
		darwin_pll_update(j, pll, PLL_MODE, PLL_UPDATE_BYPASS, PLL_UPDATE_BYPASS);
		darwin_pll_update(j, pll, PLL_MODE, PLL_RESET_N, PLL_RESET_N);
		return true;
	case DARWIN_PLL_TRION:
	case DARWIN_PLL_LUCID:
	case DARWIN_PLL_LUCID_5LPE:
		/* clk_trion_pll_configure(), which is also clk_lucid_pll_configure() */
		darwin_pll_write(j, pll, l->l, c->l);
		darwin_pll_write(j, pll, l->cal_l, cal);
		darwin_pll_write_config(j, pll, l->alpha, c->alpha);
		darwin_pll_write_config(j, pll, l->config, c->config_ctl);
		darwin_pll_write_config(j, pll, l->config_u, c->config_ctl_hi);
		darwin_pll_write_config(j, pll, l->config_u1, c->config_ctl_hi1);
		darwin_pll_write_config(j, pll, l->user, c->user_ctl);
		darwin_pll_write_config(j, pll, l->user_u, c->user_ctl_hi);
		darwin_pll_write_config(j, pll, l->user_u1, c->user_ctl_hi1);
		darwin_pll_write_config(j, pll, l->test, c->test_ctl);
		darwin_pll_write_config(j, pll, l->test_u, c->test_ctl_hi);
		darwin_pll_write_config(j, pll, l->test_u1, c->test_ctl_hi1);
		darwin_pll_update(j, pll, PLL_MODE, PLL_UPDATE_BYPASS, PLL_UPDATE_BYPASS);
		break;
	case DARWIN_PLL_LUCID_EVO:
	case DARWIN_PLL_LUCID_OLE:
		/* clk_lucid_evo_pll_configure(), clk_lucid_ole_pll_configure(): the calibration in L's upper half */
		darwin_pll_write(j, pll, l->l, (c->l & 0xffff) | cal << PLL_EVO_CAL_L_SHIFT |
		    (pll->type == DARWIN_PLL_LUCID_OLE ? (c->cal_l_ringosc != 0 ? c->cal_l_ringosc : cal) << PLL_OLE_RINGOSC_SHIFT : 0));
		darwin_pll_write_config(j, pll, l->alpha, c->alpha);
		darwin_pll_write_config(j, pll, l->config, c->config_ctl);
		darwin_pll_write_config(j, pll, l->config_u, c->config_ctl_hi);
		darwin_pll_write_config(j, pll, l->config_u1, c->config_ctl_hi1);
		darwin_pll_write_config(j, pll, l->user, c->user_ctl);
		darwin_pll_write_config(j, pll, l->user_u, c->user_ctl_hi);
		darwin_pll_write_config(j, pll, l->test, c->test_ctl);
		darwin_pll_write_config(j, pll, l->test_u, c->test_ctl_hi);
		darwin_pll_write_config(j, pll, l->test_u1, c->test_ctl_hi1);
		darwin_pll_write_config(j, pll, l->test_u2, c->test_ctl_hi2);
		break;
	case DARWIN_PLL_ZONDA:
		/* clk_zonda_pll_configure(): in bypass */
		darwin_pll_write(j, pll, l->l, c->l);
		darwin_pll_write_config(j, pll, l->alpha, c->alpha);
		darwin_pll_write_config(j, pll, l->config, c->config_ctl);
		darwin_pll_write_config(j, pll, l->config_u, c->config_ctl_hi);
		darwin_pll_write_config(j, pll, l->config_u1, c->config_ctl_hi1);
		darwin_pll_write_config(j, pll, l->user, c->user_ctl);
		darwin_pll_write_config(j, pll, l->test, c->test_ctl);
		darwin_pll_write_config(j, pll, l->test_u, c->test_ctl_hi);
		darwin_pll_write_config(j, pll, l->test_u1, c->test_ctl_hi1);
		darwin_pll_update(j, pll, PLL_MODE, PLL_BYPASSNL, 0);
		break;
	}
	/* the kinds with a run mode: outputs off, standby, out of reset */
	darwin_pll_update(j, pll, PLL_MODE, PLL_OUTCTRL, 0);
	darwin_pll_write(j, pll, l->opmode, PLL_STANDBY);
	darwin_pll_update(j, pll, PLL_MODE, PLL_RESET_N, PLL_RESET_N);
	return true;
}

/* A PLL in the voting mode: this processor's vote, and the wait until it runs (locks, for Lucid 5LPE and EVO) */
static inline bool
darwin_pll_vote_on(struct darwin_cc_journal *j, const struct darwin_pll *pll)
{
	bool lucid = pll->type == DARWIN_PLL_LUCID_5LPE || pll->type == DARWIN_PLL_LUCID_EVO || pll->type == DARWIN_PLL_LUCID_OLE;

	if (pll->vote == 0) {
		darwin_say("pll: %s %s is in the voting mode and nobody said where its vote is: not started\n", pll->cc->name,
		    pll->name);
		return false;
	}
	if (!darwin_cc_vote_on(j, pll->cc, pll->vote, pll->vote_bit, 0, pll->name)) {
		return false;
	}
	return lucid ? darwin_pll_wait(pll, PLL_LOCK_DET, "lock") : darwin_pll_wait(pll, PLL_ACTIVE_FLAG, "become active");
}

/*
 * The PLL started, as Linux's enable for its kind starts it: waited for until it locks, then its outputs
 * on. A PLL that runs already is left alone (true, nothing written); one in the voting mode is voted
 * for (darwin_pll_vote_on()). False, and said, when it does not lock: what was written is in the
 * journal, to be put back.
 */
static inline bool __attribute__((unused))
darwin_pll_enable(struct darwin_cc_journal *j, const struct darwin_pll *pll)
{
	const struct darwin_pll_layout *l;
	uint32_t mode;

	if (!darwin_pll_usable(pll)) {
		return false;
	}
	l = darwin_pll_layout(pll);
	if (darwin_pll_voted(pll)) {
		return darwin_pll_vote_on(j, pll);
	}
	mode = darwin_pll_rd(pll, PLL_MODE);
	switch (pll->type) {
	case DARWIN_PLL_DEFAULT:
		/* clk_alpha_pll_enable(): out of bypass, 5 us, out of reset, locked, the output on */
		if ((mode & (PLL_BYPASSNL | PLL_RESET_N | PLL_OUTCTRL)) == (PLL_BYPASSNL | PLL_RESET_N | PLL_OUTCTRL)) {
			return true;
		}
		darwin_pll_update(j, pll, PLL_MODE, PLL_BYPASSNL, PLL_BYPASSNL);
		spin_us(5);
		darwin_pll_update(j, pll, PLL_MODE, PLL_RESET_N, PLL_RESET_N);
		if (!darwin_pll_wait(pll, PLL_LOCK_DET, "lock")) {
			return false;
		}
		darwin_pll_update(j, pll, PLL_MODE, PLL_OUTCTRL, PLL_OUTCTRL);
		return true;
	case DARWIN_PLL_ZONDA:
		/* clk_zonda_pll_enable(): out of bypass, 1 us, out of reset, run; locked in frequency in CFA, else in phase */
		if (darwin_pll_running(pll)) {
			return true;
		}
		darwin_pll_update(j, pll, PLL_MODE, PLL_BYPASSNL, PLL_BYPASSNL);
		spin_us(1);
		darwin_pll_update(j, pll, PLL_MODE, PLL_RESET_N, PLL_RESET_N);
		darwin_pll_write(j, pll, l->opmode, PLL_RUN);
		if (darwin_pll_rd(pll, l->test) & PLL_ZONDA_STAY_IN_CFA ? !darwin_pll_wait(pll, PLL_FREQ_LOCK_DET, "lock in frequency") :
		    !darwin_pll_wait(pll, PLL_LOCK_DET, "lock")) {
			return false;
		}
		darwin_pll_update(j, pll, l->user, PLL_ZONDA_OUT_MASK, PLL_ZONDA_OUT_MASK);
		darwin_pll_update(j, pll, PLL_MODE, PLL_OUTCTRL, PLL_OUTCTRL);
		return true;
	case DARWIN_PLL_FABIA:
		/* alpha_pll_fabia_enable(): output off, standby, out of reset, run */
		if (darwin_pll_running(pll)) {
			return true;
		}
		darwin_pll_update(j, pll, PLL_MODE, PLL_OUTCTRL, 0);
		darwin_pll_write(j, pll, l->opmode, PLL_STANDBY);
		darwin_pll_update(j, pll, PLL_MODE, PLL_RESET_N, PLL_RESET_N);
		break;
	default:
		/* alpha_pll_trion_enable() (Trion, Lucid), alpha_pll_lucid_5lpe_enable(), alpha_pll_lucid_evo_enable(): run */
		if (darwin_pll_running(pll)) {
			return true;
		}
		if (pll->type != DARWIN_PLL_TRION && pll->type != DARWIN_PLL_LUCID) {
			darwin_pll_update(j, pll, PLL_MODE, PLL_RESET_N, PLL_RESET_N);
		}
		break;
	}
	darwin_pll_write(j, pll, l->opmode, PLL_RUN);
	if (!darwin_pll_wait(pll, PLL_LOCK_DET, "lock")) {
		return false;
	}
	darwin_pll_update(j, pll, l->user, PLL_OUT_MASK, PLL_OUT_MASK);
	darwin_pll_update(j, pll, PLL_MODE, PLL_OUTCTRL, PLL_OUTCTRL);
	return true;
}

/*
 * The PLL stopped now, as Linux's disable for its kind does, and not through the journal (what the
 * journal holds is still put back by the undo). A PLL in the voting mode loses this processor's vote
 * only; it runs on for its other voters.
 */
static inline bool __attribute__((unused))
darwin_pll_disable(const struct darwin_pll *pll)
{
	const struct darwin_pll_layout *l;

	if (!darwin_pll_usable(pll)) {
		return false;
	}
	l = darwin_pll_layout(pll);
	if (darwin_pll_voted(pll)) {
		if (pll->vote != 0 && pll->vote_bit < 32) {
			wr(pll->cc->base + pll->vote, rd(pll->cc->base + pll->vote) & ~(1u << pll->vote_bit));
		}
		return true;
	}
	wr(pll->cc->base + pll->offset + PLL_MODE, darwin_pll_rd(pll, PLL_MODE) & ~PLL_OUTCTRL);
	switch (pll->type) {
	case DARWIN_PLL_DEFAULT:
		/* clk_alpha_pll_disable(): two of the output's ticks, then reset and bypass */
		spin_us(1);
		wr(pll->cc->base + pll->offset + PLL_MODE, darwin_pll_rd(pll, PLL_MODE) & ~(PLL_RESET_N | PLL_BYPASSNL));
		return true;
	case DARWIN_PLL_ZONDA:
		wr(pll->cc->base + pll->offset + l->user, darwin_pll_rd(pll, l->user) & ~PLL_ZONDA_OUT_MASK);
		wr(pll->cc->base + pll->offset + PLL_MODE, darwin_pll_rd(pll, PLL_MODE) & ~(PLL_RESET_N | PLL_BYPASSNL));
		wr(pll->cc->base + pll->offset + l->opmode, PLL_STANDBY);
		return true;
	default:
		wr(pll->cc->base + pll->offset + l->user, darwin_pll_rd(pll, l->user) & ~PLL_OUT_MASK);
		wr(pll->cc->base + pll->offset + l->opmode, PLL_STANDBY);
		return true;
	}
}

/*
 * The rate a PLL's L and fraction make of `parent_khz' (alpha_pll_calc_rate()): of the default kind the
 * fraction counts only with ALPHA_EN, and is the top 32 of its 40 bits.
 */
static inline uint32_t __attribute__((unused))
darwin_pll_khz(const struct darwin_pll *pll, uint32_t parent_khz)
{
	const struct darwin_pll_layout *l;
	uint64_t alpha = 0, khz;
	uint32_t lval, shift = 16;

	if (pll == NULL || pll->cc == NULL || pll->cc->base == 0 || pll->type >= DARWIN_PLL_TYPES) {
		return 0;
	}
	l = darwin_pll_layout(pll);
	lval = darwin_pll_rd(pll, l->l);
	if (pll->type == DARWIN_PLL_LUCID_EVO || pll->type == DARWIN_PLL_LUCID_OLE) {
		lval &= 0xffff;         /* (the calibration is above) */
	}
	if (pll->type == DARWIN_PLL_DEFAULT) {
		if (darwin_pll_rd(pll, l->user) & PLL_ALPHA_EN) {
			alpha = ((uint64_t)(darwin_pll_rd(pll, l->alpha_u) & 0xff) << 32 | darwin_pll_rd(pll, l->alpha)) >> 8;
		}
		shift = 32;
	} else {
		alpha = darwin_pll_rd(pll, l->alpha);
	}
	khz = (uint64_t)parent_khz * lval + (((uint64_t)parent_khz * alpha) >> shift);
	return khz > UINT32_MAX ? UINT32_MAX : (uint32_t)khz;
}

/*
 * One of the outputs behind the PLL's post-dividers, from USER_CTL: the even output's divider at [11:8]
 * (the field is the divider less one), the odd's at [15:12] (the field is the divider, 0 as 1). These are
 * the tables every controller of Linux's has for them (post_div_table_*_out_even, _odd); a chip whose
 * table says otherwise divides by its own.
 */
static inline uint32_t __attribute__((unused))
darwin_pll_out_khz(const struct darwin_pll *pll, uint32_t parent_khz, bool odd)
{
	uint32_t field, khz = darwin_pll_khz(pll, parent_khz);

	if (khz == 0) {
		return 0;
	}
	field = darwin_pll_rd(pll, darwin_pll_layout(pll)->user) >> (PLL_POST_DIV_SHIFT + (odd ? 4 : 0)) & 0xf;
	return khz / (odd ? (field != 0 ? field : 1) : field + 1);
}

/*
 * L and a fraction of `bits' bits that make `want_khz' of `parent_khz', the fraction rounded up as
 * alpha_pll_round_rate() rounds it: 16 bits for all kinds but the default, whose fraction is given as
 * its top 32 bits (written as clk_alpha_pll_set_rate() writes it: alpha = a << 8, alpha_hi = a >> 24).
 * False when L would be 0 or past what the register holds.
 */
static inline bool __attribute__((unused))
darwin_pll_plan(uint32_t parent_khz, uint32_t want_khz, unsigned bits, uint32_t *l, uint32_t *alpha)
{
	uint64_t remainder, fraction;
	uint32_t whole;

	if (parent_khz == 0 || want_khz < parent_khz || (bits != 16 && bits != 32)) {
		return false;
	}
	whole = want_khz / parent_khz;
	remainder = want_khz % parent_khz;
	fraction = (remainder << bits) / parent_khz;
	if (fraction * parent_khz != remainder << bits) {
		fraction++;
	}
	if (fraction >> bits) {         /* (rounded up into the next whole) */
		whole++;
		fraction = 0;
	}
	if (whole > 0xffff) {
		return false;
	}
	*l = whole;
	*alpha = (uint32_t)fraction;
	return true;
}

#endif /* DARWIN_QCOM_PLL_H */
