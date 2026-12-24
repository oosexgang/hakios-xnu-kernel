/*
 * Qualcomm's alpha PLLs as the drivers share them (bsd/dev/board/soc/qcom_pll.h), against a model of them in
 * a clock controller (pll_model.h, cc_model.h): each kind configured, started and waited for in Linux's
 * order, its rate read back; a PLL that never locks given up on after a bounded wait with its output
 * still off; one that runs already, or that its voters run, left alone; the journal taking each back
 * down; nothing touched through a controller that is not mapped.
 *
 *   qcom_pll_test SCENARIO
 */
#include "fakekernel.h"

#include "pll_model.h"

static uint32_t rd(vm_offset_t address) { return pll_model_rd(address); }
static void wr(vm_offset_t address, uint32_t value) { pll_model_wr(address, value); }

#include "board/qcom_pll.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define XO_KHZ                  19200
static struct darwin_cc camcc = { .name = "camcc", .base = CC_MODEL_BASE };
static struct darwin_cc_journal journal;

static void
fresh(void)
{
	pll_model_reset();
	memset(&journal, 0, sizeof(journal));
}

/* every register of a PLL as it was before: the model's values against a copy taken then */
static bool
as_before(const uint32_t *before)
{
	for (unsigned i = 0; i < cc_model.count; i++) {
		if (cc_model.reg[i].value != before[i]) {
			fprintf(stderr, "register %#x is %#x, was %#x\n", cc_model.reg[i].offset, cc_model.reg[i].value, before[i]);
			return false;
		}
	}
	return true;
}

static void
remember(uint32_t *before)
{
	for (unsigned i = 0; i < cc_model.count; i++) {
		before[i] = cc_model.reg[i].value;
	}
}

static void
faultless(void)
{
	CHECK(pll_model.output_before_lock == 0, "an output on before its PLL locked (%u)", pll_model.output_before_lock);
	CHECK(pll_model.written_while_running == 0, "a running PLL's configuration written (%u)", pll_model.written_while_running);
	CHECK(cc_model.elsewhere == 0, "%u accesses where no register is", cc_model.elsewhere);
}

/*
 * A Lucid as camcc's PLL0 on an SM7325 (camcc-sc7280.c's cam_cc_pll0_config): 1200 MHz, its even output
 * 600, its odd 400. Written in Linux's order; run before the wait, the outputs after the lock; the undo
 * leaves every register as it was.
 */
static void
lucid(void)
{
	static const struct darwin_pll_config config = { .l = 0x3e, .alpha = 0x8000, .config_ctl = 0x20485699,
		                                          .config_ctl_hi = 0x00002261, .config_ctl_hi1 = 0x329a299c,
		                                          .user_ctl = 0x00003101, .user_ctl_hi = 0x00000805 };
	struct darwin_pll pll = { .cc = &camcc, .offset = 0x0, .type = DARWIN_PLL_LUCID, .name = "pll0" };
	uint32_t before[CC_MODEL_REGS];
	int run, outputs, outctrl;

	fresh();
	pll_model_add(0x0, PLLM_LUCID, 0);
	remember(before);
	CHECK(darwin_pll_configure(&journal, &pll, &config), "configured");
	CHECK(cc_model_value(0x04) == 0x3e && cc_model_value(0x08) == 0x44 && cc_model_value(0x40) == 0x8000, "L %#x, cal_l %#x, alpha %#x",
	    cc_model_value(0x04), cc_model_value(0x08), cc_model_value(0x40));
	CHECK(cc_model_value(0x18) == 0x20485699 && cc_model_value(0x1c) == 0x2261 && cc_model_value(0x20) == 0x329a299c,
	    "config_ctl %#x %#x %#x", cc_model_value(0x18), cc_model_value(0x1c), cc_model_value(0x20));
	CHECK(cc_model_value(0x0c) == 0x3101 && cc_model_value(0x10) == 0x805, "user_ctl %#x %#x", cc_model_value(0x0c), cc_model_value(0x10));
	CHECK(cc_model.reg[cc_model_find(0x14)].writes == 0 && cc_model.reg[cc_model_find(0x24)].writes == 0, "what is 0 not written");
	CHECK((cc_model_value(0x00) & (1u << 23 | 1u << 2 | 1u)) == (1u << 23 | 1u << 2), "update bypass, out of reset, output off: %#x",
	    cc_model_value(0x00));
	CHECK(!darwin_pll_running(&pll), "not running yet");
	CHECK(darwin_pll_enable(&journal, &pll), "started");
	CHECK(darwin_pll_running(&pll), "and running");
	run = pll_model_logged(0x38, 1, 1);
	outputs = pll_model_logged(0x0c, 7, 7);
	outctrl = pll_model_logged(0x00, 1, 1);
	CHECK(run >= 0 && outputs > run && outctrl > outputs, "run (%d), then the outputs (%d), then the main output (%d)", run, outputs, outctrl);
	CHECK(cc_model.reg[cc_model_find(0x38)].writes == 1, "the run mode written once (standby was there): %u",
	    cc_model.reg[cc_model_find(0x38)].writes);
	CHECK(darwin_pll_khz(&pll, XO_KHZ) == 1200000, "1200 MHz: %u kHz", darwin_pll_khz(&pll, XO_KHZ));
	CHECK(darwin_pll_out_khz(&pll, XO_KHZ, false) == 600000 && darwin_pll_out_khz(&pll, XO_KHZ, true) == 400000,
	    "even %u, odd %u", darwin_pll_out_khz(&pll, XO_KHZ, false), darwin_pll_out_khz(&pll, XO_KHZ, true));
	faultless();
	CHECK(darwin_cc_undo(&journal) == 0, "undone");
	CHECK(as_before(before), "every register as it was");
	CHECK(!darwin_pll_running(&pll), "stopped");
	faultless();
}

/* a PLL that never locks: refused after a bounded wait, its outputs never on; what was written put back */
static void
never_locks(void)
{
	static const struct darwin_pll_config config = { .l = 0x3e, .config_ctl = 0x20485699 };
	struct darwin_pll pll = { .cc = &camcc, .offset = 0x1000, .type = DARWIN_PLL_LUCID, .name = "dead" };
	uint32_t before[CC_MODEL_REGS];
	unsigned reads;

	fresh();
	pll_model_add(0x1000, PLLM_LUCID, 0);
	pll_model.pll[0].stuck = true;
	remember(before);
	CHECK(darwin_pll_configure(&journal, &pll, &config), "configured");
	reads = cc_model.reads;
	CHECK(!darwin_pll_enable(&journal, &pll), "refused");
	CHECK(cc_model.reads - reads <= PLL_LOCK_US + 8, "after a bounded wait: %u reads", cc_model.reads - reads);
	CHECK(!(cc_model_value(0x1000) & 1) && !(cc_model_value(0x100c) & 7), "the outputs left off: mode %#x, user %#x",
	    cc_model_value(0x1000), cc_model_value(0x100c));
	CHECK(darwin_cc_undo(&journal) == 0 && as_before(before), "put back");
	faultless();

	/* every kind: none turns an output on without its lock */
	for (int kind = DARWIN_PLL_DEFAULT; kind < DARWIN_PLL_TYPES; kind++) {
		struct darwin_pll any = { .cc = &camcc, .offset = 0x2000, .type = (uint8_t)kind, .name = "dead" };

		fresh();
		pll_model_add(0x2000, kind, 0);
		pll_model.pll[0].stuck = true;
		CHECK(darwin_pll_configure(&journal, &any, &config) && !darwin_pll_enable(&journal, &any), "%s refused",
		    darwin_pll_type_names[kind]);
		CHECK(!(cc_model_value(0x2000) & 1), "%s: its output off", darwin_pll_type_names[kind]);
		faultless();
	}
}

/* a PLL that runs is somebody else's: its configuration refused, nothing written; started again, nothing done */
static void
running_left_alone(void)
{
	static const struct darwin_pll_config config = { .l = 0x30 };

	for (int kind = DARWIN_PLL_DEFAULT; kind < DARWIN_PLL_TYPES; kind++) {
		struct darwin_pll pll = { .cc = &camcc, .offset = 0x0, .type = (uint8_t)kind, .name = "theirs" };

		fresh();
		pll_model_add(0x0, kind, 1u | 2u | 4u);         /* output on, out of bypass, out of reset */
		if (pll_model_kind[kind].opmode != 0) {
			pll_model_set(pll_model_kind[kind].opmode, 1);
		}
		CHECK(darwin_pll_running(&pll), "%s: running", darwin_pll_type_names[kind]);
		CHECK(!darwin_pll_configure(&journal, &pll, &config), "%s: configuration refused", darwin_pll_type_names[kind]);
		CHECK(darwin_pll_enable(&journal, &pll), "%s: enabled already", darwin_pll_type_names[kind]);
		CHECK(cc_model.writes == 0 && journal.count == 0, "%s: nothing written (%u) or journaled (%u)", darwin_pll_type_names[kind],
		    cc_model.writes, journal.count);
	}
}

/* a Zonda: out of bypass, then reset, then run; in CFA the frequency lock is waited for, else the phase lock */
static void
zonda(void)
{
	/* camcc's PLL2 on an SM7325, its "1440MHz Configuration" (camcc-sc7280.c's cam_cc_pll2_config) */
	static const struct darwin_pll_config config = { .l = 0x4b, .config_ctl = 0x08200800, .config_ctl_hi = 0x05028011,
		                                          .config_ctl_hi1 = 0x08000000 };
	struct darwin_pll pll = { .cc = &camcc, .offset = 0x2000, .type = DARWIN_PLL_ZONDA, .name = "pll2" };
	uint32_t before[CC_MODEL_REGS];
	int bypass, run;

	fresh();
	pll_model_add(0x2000, PLLM_ZONDA, 2);           /* (left out of bypass by somebody: configure puts it in) */
	remember(before);
	CHECK(darwin_pll_configure(&journal, &pll, &config), "configured");
	CHECK(!(cc_model_value(0x2000) & 2) && (cc_model_value(0x2000) & 4), "in bypass, out of reset: %#x", cc_model_value(0x2000));
	pll_model.logged = 0;
	CHECK(darwin_pll_enable(&journal, &pll), "started");
	bypass = pll_model_logged(0x2000, 2, 2);
	run = pll_model_logged(0x2028, 1, 1);
	CHECK(bypass >= 0 && run > bypass && (cc_model_value(0x200c) & 0xf) == 0xf, "bypass %d, run %d; outputs %#x", bypass, run,
	    cc_model_value(0x200c));
	CHECK(darwin_pll_khz(&pll, XO_KHZ) == 1440000, "1440 MHz: %u", darwin_pll_khz(&pll, XO_KHZ));
	CHECK(darwin_cc_undo(&journal) == 0 && as_before(before), "put back");
	faultless();

	/* in CFA: no phase lock is ever said, the frequency lock is */
	fresh();
	pll_model_add(0x2000, PLLM_ZONDA, 0);
	pll_model_set(0x201c, 1u << 16);
	CHECK(darwin_pll_configure(&journal, &pll, &config) && darwin_pll_enable(&journal, &pll), "started in CFA");
	CHECK((rd(CC_MODEL_BASE + 0x2000) & (1u << 29 | 1u << 31)) == 1u << 29, "locked in frequency only: %#x",
	    rd(CC_MODEL_BASE + 0x2000));
	faultless();
	CHECK(darwin_pll_disable(&pll), "stopped");
	CHECK((cc_model_value(0x2000) & 7) == 0 && (cc_model_value(0x200c) & 0xf) == 0 && cc_model_value(0x2028) == 0,
	    "outputs, bypass, reset and run mode off: mode %#x, user %#x, opmode %#x", cc_model_value(0x2000), cc_model_value(0x200c),
	    cc_model_value(0x2028));
}

/* the default kind: out of bypass, out of reset, locked, output on; a 40-bit fraction counted only with ALPHA_EN */
static void
default_kind(void)
{
	/* 19.2 MHz * (52 + 1/4): L 52, the 40-bit alpha 0x40_0000_0000 */
	static const struct darwin_pll_config config = { .l = 52, .alpha = 0, .alpha_hi = 0x40, .config_ctl = 0x4001055b,
		                                          .user_ctl = PLL_ALPHA_EN | 1, .user_ctl_mask = PLL_ALPHA_EN | 1 };
	struct darwin_pll pll = { .cc = &camcc, .offset = 0x0, .type = DARWIN_PLL_DEFAULT, .name = "gpll" };
	int bypass, reset, outctrl;

	fresh();
	pll_model_add(0x0, PLLM_DEFAULT, 0);
	pll_model_set(0x10, 0xf00);                     /* USER_CTL bits nobody asked to change */
	CHECK(darwin_pll_configure(&journal, &pll, &config), "configured");
	CHECK(cc_model_value(0x10) == (0xf00 | PLL_ALPHA_EN | 1), "only the bits of the mask: %#x", cc_model_value(0x10));
	CHECK(cc_model_value(0x18) == 0x4001055b && cc_model_value(0x0c) == 0x40, "config %#x, alpha_u %#x", cc_model_value(0x18),
	    cc_model_value(0x0c));
	CHECK(darwin_pll_enable(&journal, &pll), "started");
	bypass = pll_model_logged(0x0, 2, 2);
	reset = pll_model_logged(0x0, 4, 4);
	outctrl = pll_model_logged(0x0, 1, 1);
	CHECK(bypass >= 0 && reset > bypass && outctrl > reset, "bypass %d, reset %d, output %d", bypass, reset, outctrl);
	CHECK(darwin_pll_khz(&pll, XO_KHZ) == 52 * XO_KHZ + XO_KHZ / 4, "%u kHz", darwin_pll_khz(&pll, XO_KHZ));
	pll_model_set(0x10, 0);
	CHECK(darwin_pll_khz(&pll, XO_KHZ) == 52 * XO_KHZ, "without ALPHA_EN the fraction does not count: %u", darwin_pll_khz(&pll, XO_KHZ));
	CHECK(darwin_pll_disable(&pll) && (cc_model_value(0x0) & 7) == 0, "stopped: %#x", cc_model_value(0x0));
	faultless();
}

/* Fabia and Trion: the fraction where each kind has it, the run mode, and the Trion's calibration L */
static void
fabia_and_trion(void)
{
	static const struct darwin_pll_config config = { .l = 0x1f, .alpha = 0x4000, .config_ctl = 0x20485699, .user_ctl = 0x100 };
	struct darwin_pll fabia = { .cc = &camcc, .offset = 0x0, .type = DARWIN_PLL_FABIA, .name = "fabia" };
	struct darwin_pll trion = { .cc = &camcc, .offset = 0x1000, .type = DARWIN_PLL_TRION, .name = "trion" };
	uint32_t before[CC_MODEL_REGS];

	fresh();
	pll_model_add(0x0, PLLM_FABIA, 0);
	pll_model_add(0x1000, PLLM_TRION, 0);
	remember(before);
	CHECK(darwin_pll_configure(&journal, &fabia, &config) && darwin_pll_enable(&journal, &fabia), "Fabia started");
	CHECK(cc_model_value(0x38) == 0x4000 && cc_model_value(0x14) == 0x20485699 && cc_model_value(0x2c) == 1,
	    "FRAC %#x, config %#x, opmode %#x", cc_model_value(0x38), cc_model_value(0x14), cc_model_value(0x2c));
	CHECK(darwin_pll_khz(&fabia, XO_KHZ) == 0x1f * XO_KHZ + XO_KHZ / 4, "%u", darwin_pll_khz(&fabia, XO_KHZ));
	CHECK(darwin_pll_configure(&journal, &trion, &config) && darwin_pll_enable(&journal, &trion), "Trion started");
	CHECK(cc_model_value(0x1008) == 0x44 && cc_model_value(0x1040) == 0x4000 && cc_model_value(0x1038) == 1,
	    "cal_l %#x, alpha %#x, opmode %#x", cc_model_value(0x1008), cc_model_value(0x1040), cc_model_value(0x1038));
	CHECK(darwin_pll_out_khz(&trion, XO_KHZ, false) == darwin_pll_khz(&trion, XO_KHZ) / 2, "even output halved");
	CHECK(darwin_cc_undo(&journal) == 0 && as_before(before), "both put back, the last first");
	faultless();
}

/* Lucid EVO and OLE: their calibration in L's upper half, read past for the rate; 5LPE and EVO voted in USER_CTL */
static void
lucid_evo_and_ole(void)
{
	static const struct darwin_pll_config config = { .l = 0x3e, .alpha = 0x8000, .config_ctl = 0x20485699, .user_ctl = 0x1 };
	static const struct darwin_pll_config ole_config = { .l = 0x3e, .alpha = 0x8000, .cal_l = 0x44, .cal_l_ringosc = 0x30 };
	struct darwin_pll evo = { .cc = &camcc, .offset = 0x0, .type = DARWIN_PLL_LUCID_EVO, .name = "evo" };
	struct darwin_pll ole = { .cc = &camcc, .offset = 0x1000, .type = DARWIN_PLL_LUCID_OLE, .name = "ole" };

	fresh();
	pll_model_add(0x0, PLLM_LUCID_EVO, 0);
	pll_model_add(0x1000, PLLM_LUCID_OLE, 0);
	CHECK(darwin_pll_configure(&journal, &evo, &config) && darwin_pll_enable(&journal, &evo), "EVO started");
	CHECK(cc_model_value(0x10) == (0x44u << 16 | 0x3e) && cc_model_value(0x14) == 0x8000 && cc_model_value(0x04) == 1,
	    "L %#x, alpha %#x, opmode %#x", cc_model_value(0x10), cc_model_value(0x14), cc_model_value(0x04));
	CHECK(darwin_pll_khz(&evo, XO_KHZ) == 1200000, "1200 MHz: %u", darwin_pll_khz(&evo, XO_KHZ));
	CHECK(darwin_pll_configure(&journal, &ole, &ole_config) && darwin_pll_enable(&journal, &ole), "OLE started");
	CHECK(cc_model_value(0x1010) == (0x30u << 24 | 0x44u << 16 | 0x3e), "L with both calibrations: %#x", cc_model_value(0x1010));
	CHECK(darwin_pll_khz(&ole, XO_KHZ) == 1200000, "1200 MHz: %u", darwin_pll_khz(&ole, XO_KHZ));
	faultless();

	/* configured by the boot loader and left in reset: the enable of Lucid 5LPE and EVO takes it out (a Trion's does not) */
	for (int kind = DARWIN_PLL_LUCID_5LPE; kind <= DARWIN_PLL_LUCID_OLE; kind++) {
		struct darwin_pll pll = { .cc = &camcc, .offset = 0x2000, .type = (uint8_t)kind, .name = "in reset" };

		fresh();
		pll_model_add(0x2000, kind, 0);
		CHECK(darwin_pll_enable(&journal, &pll) && (cc_model_value(0x2000) & 4), "%s: out of reset and started: %#x",
		    darwin_pll_type_names[kind], cc_model_value(0x2000));
		faultless();
	}
}

/*
 * A PLL in the voting mode (GCC's GPLLs, which other processors use too): this processor's vote cast
 * and the PLL waited for, nothing of the PLL itself written; the undo withdraws the vote only. One
 * whose vote nobody named is not started, and one whose voters never get it running is said.
 */
static void
voted(void)
{
	struct darwin_pll gpll = { .cc = &camcc, .offset = 0x0, .type = DARWIN_PLL_DEFAULT, .name = "gpll0", .vote = 0x52000,
		                   .vote_bit = 0 };
	struct darwin_pll evo = { .cc = &camcc, .offset = 0x1000, .type = DARWIN_PLL_LUCID_EVO, .name = "gpll9", .vote = 0x52000,
		                  .vote_bit = 9 };
	static const struct darwin_pll_config config = { .l = 0x30 };

	fresh();
	pll_model_add(0x0, PLLM_DEFAULT, 1u << 20);
	pll_model_add(0x1000, PLLM_LUCID_EVO, 0);
	pll_model_set(0x1018, 1u << 25);
	cc_model_add(0x52000, CCM_VOTE, 1u << 4);       /* (another processor's vote) */
	pll_model.pll[0].vote = 0x52000;
	pll_model.pll[1].vote = 0x52000;
	pll_model.pll[1].vote_bit = 9;
	CHECK(!darwin_pll_configure(&journal, &gpll, &config), "its configuration is its voters'");
	CHECK(darwin_pll_enable(&journal, &gpll), "voted on");
	CHECK(cc_model_value(0x52000) == (1u << 4 | 1u), "our bit beside theirs: %#x", cc_model_value(0x52000));
	CHECK(cc_model.reg[cc_model_find(0x0)].writes == 0, "nothing of the PLL itself written");
	CHECK(darwin_pll_enable(&journal, &evo), "an EVO voted on in USER_CTL's mode");
	CHECK(cc_model_value(0x52000) == (1u << 4 | 1u << 9 | 1u), "its bit: %#x", cc_model_value(0x52000));
	CHECK(darwin_cc_undo(&journal) == 0 && cc_model_value(0x52000) == 1u << 4, "both votes withdrawn, theirs kept: %#x",
	    cc_model_value(0x52000));

	gpll.vote = 0;
	CHECK(!darwin_pll_enable(&journal, &gpll), "no vote register named: refused");
	CHECK(cc_model_value(0x52000) == 1u << 4, "and no vote cast");

	gpll.vote = 0x52000;
	pll_model.pll[0].stuck = true;
	CHECK(!darwin_pll_enable(&journal, &gpll), "voted for, never active: refused");
	darwin_cc_undo(&journal);
	CHECK(cc_model_value(0x52000) == 1u << 4, "the vote withdrawn again");
	CHECK(cc_model.elsewhere == 0, "nothing else touched");
}

/* L and the fraction for a rate, as Linux rounds them */
static void
plan(void)
{
	uint32_t l = 0, alpha = 0;

	CHECK(darwin_pll_plan(XO_KHZ, 1200000, 16, &l, &alpha) && l == 62 && alpha == 0x8000, "1200 MHz: L %u alpha %#x", l, alpha);
	CHECK(darwin_pll_plan(XO_KHZ, 1440000, 16, &l, &alpha) && l == 75 && alpha == 0, "1440 MHz: L %u alpha %#x", l, alpha);
	CHECK(darwin_pll_plan(XO_KHZ, 1000000, 16, &l, &alpha) && l == 52, "1000 MHz: L %u", l);
	CHECK((uint64_t)XO_KHZ * l + (((uint64_t)XO_KHZ * alpha) >> 16) >= 1000000, "rounded up, never below: %u, %#x", l, alpha);
	CHECK(darwin_pll_plan(XO_KHZ, 1000000, 32, &l, &alpha) && l == 52 &&
	    (uint64_t)XO_KHZ * l + (((uint64_t)XO_KHZ * alpha) >> 32) == 1000000, "32 bits: L %u alpha %#x", l, alpha);
	CHECK(darwin_pll_plan(100000, 199999, 16, &l, &alpha) && l == 2 && alpha == 0, "a fraction rounded up to the next L: %u %#x",
	    l, alpha);
	CHECK(!darwin_pll_plan(XO_KHZ, 9600, 16, &l, &alpha), "below the parent: refused");
	CHECK(!darwin_pll_plan(XO_KHZ, 1200000, 24, &l, &alpha), "a fraction of 24 bits: no kind has one");
	CHECK(!darwin_pll_plan(1, 0x10000, 16, &l, &alpha), "an L past 16 bits: refused");
}

/* nothing is read or written through a controller that is not mapped, or for a kind there is not */
static void
unmapped(void)
{
	static const struct darwin_pll_config config = { .l = 0x3e };
	struct darwin_cc none = { .name = "dispcc" };
	struct darwin_pll pll = { .cc = &none, .offset = 0x0, .type = DARWIN_PLL_LUCID, .name = "pll0" };
	struct darwin_pll odd = { .cc = &camcc, .offset = 0x0, .type = DARWIN_PLL_TYPES, .name = "odd" };

	fresh();
	pll_model_add(0x0, PLLM_LUCID, 0);
	CHECK(!darwin_pll_configure(&journal, &pll, &config) && !darwin_pll_enable(&journal, &pll) && !darwin_pll_disable(&pll),
	    "refused");
	CHECK(!darwin_pll_running(&pll) && darwin_pll_khz(&pll, XO_KHZ) == 0, "not running, no rate");
	CHECK(!darwin_pll_configure(&journal, &odd, &config) && !darwin_pll_enable(&journal, &odd) && darwin_pll_khz(&odd, XO_KHZ) == 0,
	    "a kind there is not: refused");
	CHECK(cc_model.reads == 0 && cc_model.writes == 0 && journal.count == 0, "nothing read (%u) or written (%u)", cc_model.reads,
	    cc_model.writes);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "lucid", lucid }, { "never_locks", never_locks }, { "running_left_alone", running_left_alone }, { "zonda", zonda },
		{ "default_kind", default_kind }, { "fabia_and_trion", fabia_and_trion }, { "lucid_evo_and_ole", lucid_evo_and_ole },
		{ "voted", voted }, { "plan", plan }, { "unmapped", unmapped },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
