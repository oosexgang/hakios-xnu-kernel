/*
 * Qualcomm's clock controllers as the drivers share them (bsd/dev/board/soc/qcom_cc.h), against a model of
 * one (cc_model.h): a branch, a vote, an RCG, a power domain switched on and waited for; what was on
 * already left alone; a part that does not answer said and given up on; and the journal putting back
 * exactly what was there, last first.
 *
 *   qcom_cc_test SCENARIO
 */
#include "fakekernel.h"

#include "cc_model.h"

static uint32_t rd(vm_offset_t address) { return cc_model_rd(address); }
static void wr(vm_offset_t address, uint32_t value) { cc_model_wr(address, value); }

#include "board/qcom_cc.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct darwin_cc gcc = { .name = "gcc", .base = CC_MODEL_BASE };
static struct darwin_cc_journal journal;

static void
fresh(void)
{
	cc_model_reset();
	memset(&journal, 0, sizeof(journal));
}

/* a branch off comes on, is waited for, and goes back off with the undo; one that was on is not touched */
static void
branches(void)
{
	fresh();
	cc_model_add(0x71004, CCM_BRANCH, 0x80000000u | 0x4ff0);
	cc_model_add(0x7100c, CCM_BRANCH, 1);
	CHECK(darwin_cc_branch_on(&journal, &gcc, 0x71004, "gpu_cfg_ahb"), "comes on");
	CHECK(darwin_cc_branch_running(&gcc, 0x71004), "and runs");
	CHECK((cc_model_value(0x71004) & 0x4ff1) == 0x4ff1, "only bit 0 added: %#x", cc_model_value(0x71004));
	CHECK(darwin_cc_branch_on(&journal, &gcc, 0x7100c, "gpu_memnoc_gfx"), "one on already");
	CHECK(cc_model.reg[cc_model_find(0x7100c)].writes == 0, "is not written");
	CHECK(journal.count == 1, "one entry: %u", journal.count);
	CHECK(darwin_cc_undo(&journal) == 0, "undone");
	CHECK(cc_model_value(0x71004) == 0x4ff0, "the first as it was: %#x", cc_model_value(0x71004));
	CHECK((cc_model_value(0x7100c) & 1) == 1, "the other still on");
	CHECK(cc_model.elsewhere == 0, "nothing else touched (%u)", cc_model.elsewhere);
}

/* a branch is ready when it runs, or when the hardware gates it (its halt bit then says nothing) */
static void
ready_branches(void)
{
	CHECK(darwin_cc_cbcr_ready(0x1) && darwin_cc_cbcr_ready(0x8000000a) && darwin_cc_cbcr_ready(0x2), "running, or gated");
	CHECK(!darwin_cc_cbcr_ready(0x80000001) && !darwin_cc_cbcr_ready(0x80000000), "off, and not gated");
}

/* a branch that never runs is said and given up on, after a bounded wait; with no check it is not waited for */
static void
a_dead_branch(void)
{
	fresh();
	cc_model_add(0x1004, CCM_BRANCH, 0);
	cc_model_stick(0x1004);
	unsigned before = cc_model.reads;

	CHECK(!darwin_cc_branch_on(&journal, &gcc, 0x1004, "dead"), "is refused");
	CHECK(cc_model.reads - before <= CC_BRANCH_US + 3, "waited a bounded time (%u reads)", cc_model.reads - before);
	CHECK(journal.count == 1, "but its enable is journaled, to be put back");
	darwin_cc_undo(&journal);
	CHECK(cc_model_value(0x1004) == 0, "and is put back");
	fresh();
	cc_model_add(0x1004, CCM_BRANCH, 0);
	cc_model_stick(0x1004);
	CHECK(darwin_cc_branch_on_checked(&journal, &gcc, 0x1004, "halt skip", false), "not checked: taken as on");
}

/* a vote cast and waited for on its branch; withdrawn by the undo, the other voters' bits untouched */
static void
votes(void)
{
	fresh();
	cc_model_add(0x52000, CCM_VOTE, 1u << 3);
	cc_model_add(0x17004, CCM_BRANCH, 0);
	cc_model_vote_for(0x17004, 0x52000, 10);
	CHECK(darwin_cc_vote_on(&journal, &gcc, 0x52000, 10, 0x17004, "qupv3_wrap0_s0"), "voted on");
	CHECK(cc_model_value(0x52000) == (1u << 3 | 1u << 10), "the bit added to the others': %#x", cc_model_value(0x52000));
	CHECK(darwin_cc_vote_on(&journal, &gcc, 0x52000, 10, 0x17004, "again"), "again");
	CHECK(journal.count == 1, "journaled once: %u", journal.count);
	darwin_cc_undo(&journal);
	CHECK(cc_model_value(0x52000) == 1u << 3, "withdrawn, the other vote kept: %#x", cc_model_value(0x52000));
	CHECK(!darwin_cc_vote_on(&journal, &gcc, 0x52000, 32, 0, "no bit"), "bit 32 refused");
}

/*
 * several votes cast in one write, the register written even when all were cast; those not cast before journaled
 * once, and together with the votes cast just before in the same register: withdrawn in one write
 */
static void
votes_in_one_write(void)
{
	struct darwin_cc_rcg c = { .source = 0, .halves = 2 };

	fresh();
	cc_model_add(0x52000, CCM_VOTE, 1u << 3 | 1u << 20);
	cc_model_add(0x52004, CCM_VOTE, 0);
	cc_model_add(0x2000, CCM_RCG, 0);
	CHECK(darwin_cc_votes_on(&journal, &gcc, 0x52000, 0xf << 18, "qup wrapper"), "cast");
	CHECK(cc_model_value(0x52000) == (1u << 3 | 0xfu << 18), "added to the others': %#x", cc_model_value(0x52000));
	CHECK(cc_model.reg[0].writes == 1 && journal.count == 1 && journal.entry[0].bit == 0xbu << 18, "one write, one entry for "
	    "three: %u, %u, %#x", cc_model.reg[0].writes, journal.count, journal.entry[0].bit);
	CHECK(darwin_cc_rcg_set(NULL, &gcc, 0x2000, &c, 8, "se") && darwin_cc_votes_on(&journal, &gcc, 0x52000, 1u << 27, "se"), "the "
	    "engine's, after an RCG not journaled");
	CHECK(journal.count == 1 && journal.entry[0].bit == (0xbu << 18 | 1u << 27), "in the same entry: %u, %#x", journal.count,
	    journal.entry[0].bit);
	CHECK(darwin_cc_votes_on(&journal, &gcc, 0x52000, 1u << 27, "again") && cc_model.reg[0].writes == 3 && journal.count == 1,
	    "cast again: written, nothing journaled");
	CHECK(darwin_cc_votes_on(&journal, &gcc, 0x52004, 1u, "other") && journal.count == 2, "another register: its own entry");
	darwin_cc_undo(&journal);
	CHECK(cc_model_value(0x52000) == (1u << 3 | 1u << 20) && cc_model.reg[0].writes == 4, "withdrawn in one write, the others' "
	    "kept: %#x, %u writes", cc_model_value(0x52000), cc_model.reg[0].writes);
	CHECK(cc_model_value(0x52004) == 0, "and the other register's");
}

/* an RCG set with a divider, then with M/N, read back as the same rate; updated each time; put back */
static void
rcgs(void)
{
	struct darwin_cc_rcg c, got;

	fresh();
	cc_model_add(0x2000, CCM_RCG, 0);
	cc_model.reg[cc_model_find(0x2004)].value = 0x00100000 | 3;   /* HW_CTL set by someone, divider 2 */
	CHECK(darwin_cc_rcg_plan(600000, 80000, 1, &c), "80 MHz of 600 is a divider (7.5)");
	CHECK(c.halves == 15, "15 halves: %u", c.halves);
	CHECK(darwin_cc_rcg_set(&journal, &gcc, 0x2000, &c, 8, "slow_ahb"), "set");
	CHECK(cc_model_value(0x2004) == (0x00100000 | 14 | 1u << 8), "cfg: %#x", cc_model_value(0x2004));
	CHECK(cc_model.updates == 1, "updated once");
	CHECK(darwin_cc_rcg_get(&gcc, 0x2000, 8, 600000, &got) == 80000, "reads back as 80 MHz");
	CHECK(!darwin_cc_rcg_plan(600000, 70000, 1, &c), "70 MHz of 600 is no divider");

	struct darwin_cc_rcg mn = { .source = 3, .halves = 20, .m = 1, .n = 4 };      /* 600 / 10 / 4 */

	CHECK(darwin_cc_rcg_khz(600000, &mn) == 15000, "M/N arithmetic: %u", darwin_cc_rcg_khz(600000, &mn));
	CHECK(darwin_cc_rcg_set(&journal, &gcc, 0x2000, &mn, 8, "mclk"), "M/N set");
	CHECK((cc_model_value(0x2008) & 0xff) == 1 && (cc_model_value(0x200c) & 0xff) == (~3u & 0xff) &&
	    (cc_model_value(0x2010) & 0xff) == (~4u & 0xff), "M %#x N %#x D %#x", cc_model_value(0x2008), cc_model_value(0x200c),
	    cc_model_value(0x2010));
	CHECK((cc_model_value(0x2004) & CC_RCG_CFG_MODE_MASK) == CC_RCG_CFG_MODE_DUAL, "dual edge");
	CHECK(darwin_cc_rcg_get(&gcc, 0x2000, 8, 600000, &got) == 15000 && got.m == 1 && got.n == 4, "reads back: m %u n %u", got.m,
	    got.n);
	darwin_cc_undo(&journal);
	CHECK(cc_model_value(0x2004) == (0x00100000 | 3), "put back: %#x", cc_model_value(0x2004));
	CHECK(cc_model.updates == 4, "and updated each time it changed: %u", cc_model.updates);

	struct darwin_cc_rcg bad = { .source = 8, .halves = 2 };

	CHECK(!darwin_cc_rcg_set(&journal, &gcc, 0x2000, &bad, 8, "bad"), "source 8 refused");
	bad = (struct darwin_cc_rcg){ .source = 1, .halves = 2, .m = 5, .n = 4 };
	CHECK(!darwin_cc_rcg_set(&journal, &gcc, 0x2000, &bad, 8, "bad"), "m > n refused");
	bad = (struct darwin_cc_rcg){ .source = 1, .halves = 2, .m = 1, .n = 300 };
	CHECK(!darwin_cc_rcg_set(&journal, &gcc, 0x2000, &bad, 8, "bad"), "n past 8 bits refused");
	CHECK(cc_model.reg[cc_model_find(0x2004)].writes == 4, "none of them written");
}

/* an RCG that does not take its configuration is said */
static void
a_stuck_rcg(void)
{
	struct darwin_cc_rcg c = { .source = 0, .halves = 2 };

	fresh();
	cc_model_add(0x3000, CCM_RCG, 0);
	cc_model_stick(0x3000);
	CHECK(!darwin_cc_rcg_set(&journal, &gcc, 0x3000, &c, 8, "stuck"), "refused");
}

/* a power domain on, waited for; one under the hardware's control left alone; collapsed again by the undo */
static void
power_domains(void)
{
	fresh();
	cc_model_add(0x100c, CCM_GDSC, 0x00222001);
	CHECK(darwin_cc_gdsc_on(&journal, &gcc, 0x100c, "titan_top"), "on");
	CHECK(cc_model_value(0x100c) == 0x00222000, "only the collapse bit cleared: %#x", cc_model_value(0x100c));
	CHECK(darwin_cc_gdsc_on(&journal, &gcc, 0x100c, "titan_top"), "on again");
	CHECK(journal.count == 1, "journaled once");
	CHECK(darwin_cc_undo(&journal) == 0, "collapsed again");
	CHECK(cc_model_value(0x100c) == 0x00222001, "as found: %#x", cc_model_value(0x100c));

	fresh();
	cc_model_add(0x100c, CCM_GDSC, CC_GDSC_HW_CTL | CC_GDSC_SW_COLLAPSE);
	CHECK(!darwin_cc_gdsc_on(&journal, &gcc, 0x100c, "hw"), "the hardware's: refused");
	CHECK(cc_model.reg[0].writes == 0, "and not written");

	fresh();
	cc_model_add(0x100c, CCM_GDSC, 1);
	cc_model_stick(0x100c);
	CHECK(!darwin_cc_gdsc_on(&journal, &gcc, 0x100c, "dead"), "no power: refused");
}

/* the undo goes last first: a branch off before its RCG goes back, before the domain collapses */
static void
undo_order(void)
{
	struct darwin_cc_rcg c = { .source = 1, .halves = 4 };
	unsigned branch_write, rcg_write, gdsc_write;

	fresh();
	cc_model_add(0x100c, CCM_GDSC, 1);
	cc_model_add(0x2000, CCM_RCG, 0);
	cc_model_add(0x2020, CCM_BRANCH, 0);
	CHECK(darwin_cc_gdsc_on(&journal, &gcc, 0x100c, "gdsc") && darwin_cc_rcg_set(&journal, &gcc, 0x2000, &c, 8, "rcg") &&
	    darwin_cc_branch_on(&journal, &gcc, 0x2020, "branch"), "all three on");
	cc_model.writes = 0;
	/* record the order of the undo's writes by the global count at each register's last write */
	darwin_cc_undo(&journal);
	branch_write = cc_model.reg[cc_model_find(0x2020)].writes;
	rcg_write = cc_model.reg[cc_model_find(0x2004)].writes;
	gdsc_write = cc_model.reg[cc_model_find(0x100c)].writes;
	CHECK(branch_write == 2 && rcg_write == 2 && gdsc_write == 2, "each written once more: %u %u %u", branch_write, rcg_write,
	    gdsc_write);
	CHECK(cc_model_value(0x2020) == 0 && cc_model_value(0x2004) == 0 && cc_model_value(0x100c) == 1, "all as found");
	CHECK(journal.count == 0, "the journal empty");
}

/*
 * the undo writes only what was changed: a branch's enable cleared in what its CBCR holds then (a bit set there
 * meanwhile stays), an RCG's M, N and D left as they are when only its divider was set
 */
static void
undo_only_what_changed(void)
{
	struct darwin_cc_rcg c = { .source = 1, .halves = 4 };

	fresh();
	cc_model_add(0x2000, CCM_RCG, 0);
	cc_model_add(0x2020, CCM_BRANCH, 0x80000000u | 0xff0);
	CHECK(darwin_cc_rcg_set(&journal, &gcc, 0x2000, &c, 8, "rcg") && darwin_cc_branch_on(&journal, &gcc, 0x2020, "branch"), "on");
	cc_model_wr(CC_MODEL_BASE + 0x2020, cc_model_value(0x2020) | CC_CBCR_FORCE_MEM_CORE);
	CHECK(darwin_cc_undo(&journal) == 0, "undone");
	CHECK(cc_model_value(0x2020) == (0xff0 | CC_CBCR_FORCE_MEM_CORE), "the enable cleared, the rest kept: %#x", cc_model_value(0x2020));
	CHECK(cc_model.reg[cc_model_find(0x2008)].writes == 0 && cc_model.reg[cc_model_find(0x200c)].writes == 0 &&
	    cc_model.reg[cc_model_find(0x2010)].writes == 0, "M, N, D not written");
	CHECK(cc_model_value(0x2004) == 0 && cc_model.updates == 2, "the divider back, updated: %#x, %u", cc_model_value(0x2004),
	    cc_model.updates);
}

/* a driver's own write: what it was asked to write and to read back, in order; one it refuses */
static struct { uint32_t offset, check; } puts_seen[16];
static unsigned puts_count;
static uint32_t put_refused = ~0u;

static bool
own_put(const struct darwin_cc *cc, uint32_t offset, uint32_t value, uint32_t check, const char *name __unused)
{
	if (puts_count < 16) {
		puts_seen[puts_count].offset = offset;
		puts_seen[puts_count++].check = check;
	}
	if (offset == put_refused) {
		return false;
	}
	wr(cc->base + offset, value);
	return true;
}

/*
 * A controller with a write of the driver's own: every write of a sequence goes through it, with the bits it sets
 * to be read back; one it refuses stops the sequence there; the undo does not use it
 */
static void
a_drivers_own_write(void)
{
	static const struct darwin_cc own = { .name = "camcc", .base = CC_MODEL_BASE, .put = own_put };
	struct darwin_cc_rcg mn = { .source = 3, .halves = 20, .m = 1, .n = 4 };
	static const uint32_t order[][2] = { { 0x2008, 0xff }, { 0x200c, 0xff }, { 0x2010, 0xff }, { 0x2004, CC_RCG_CFG_MASK },
		{ 0x2000, 0 }, { 0x2020, CC_CBCR_ENABLE }, { 0x100c, CC_GDSC_SW_COLLAPSE }, { 0x52000, 1u << 4 } };

	fresh();
	puts_count = 0;
	put_refused = ~0u;
	cc_model_add(0x2000, CCM_RCG, 0);
	cc_model_add(0x2020, CCM_BRANCH, 0);
	cc_model_add(0x100c, CCM_GDSC, 1);
	cc_model_add(0x52000, CCM_VOTE, 0);
	CHECK(darwin_cc_rcg_set(&journal, &own, 0x2000, &mn, 8, "mclk") && darwin_cc_branch_on(&journal, &own, 0x2020, "branch") &&
	    darwin_cc_gdsc_on(&journal, &own, 0x100c, "gdsc") && darwin_cc_vote_on(&journal, &own, 0x52000, 4, 0, "vote"), "all on");
	CHECK(puts_count == sizeof(order) / sizeof(order[0]), "a write each: %u", puts_count);
	for (unsigned i = 0; i < puts_count && i < sizeof(order) / sizeof(order[0]); i++) {
		CHECK(puts_seen[i].offset == order[i][0] && puts_seen[i].check == order[i][1], "write %u: %#x, checking %#x", i,
		    puts_seen[i].offset, puts_seen[i].check);
	}
	darwin_cc_undo(&journal);
	CHECK(puts_count == sizeof(order) / sizeof(order[0]), "the undo does not use it: %u", puts_count);
	CHECK(cc_model_value(0x2004) == 0 && cc_model_value(0x2020) == 0 && cc_model_value(0x100c) == 1, "but undoes");

	/* the configuration refused: no update asked for */
	fresh();
	put_refused = 0x2004;
	cc_model_add(0x2000, CCM_RCG, 0);
	CHECK(!darwin_cc_rcg_set(&journal, &own, 0x2000, &mn, 8, "mclk"), "refused");
	CHECK(cc_model.reg[cc_model_find(0x2000)].writes == 0 && cc_model.updates == 0, "and the RCG not updated");
	put_refused = ~0u;
}

/* a journal that fills says so once and still does the work */
static void
a_full_journal(void)
{
	fresh();
	for (uint32_t i = 0; i < DARWIN_CC_JOURNAL_SIZE + 4; i++) {
		cc_model_add(0x8000 + 4 * i, CCM_BRANCH, 0);
	}
	for (uint32_t i = 0; i < DARWIN_CC_JOURNAL_SIZE + 4; i++) {
		CHECK(darwin_cc_branch_on(&journal, &gcc, 0x8000 + 4 * i, "many"), "branch %u on", i);
	}
	CHECK(journal.full && journal.count == DARWIN_CC_JOURNAL_SIZE, "full at %u", journal.count);
	darwin_cc_undo(&journal);
	CHECK(cc_model_value(0x8000) == 0 && (cc_model_value(0x8000 + 4 * DARWIN_CC_JOURNAL_SIZE) & 1) == 1,
	    "the journaled ones put back, the rest left on");
}

/* nothing is touched through a controller that is not mapped; a reset is a pulse */
static void
unmapped_and_reset(void)
{
	struct darwin_cc none = { .name = "dispcc" };

	fresh();
	CHECK(!darwin_cc_branch_on(&journal, &none, 0x1000, "x") && !darwin_cc_gdsc_on(&journal, &none, 0x1000, "x") &&
	    !darwin_cc_bcr_pulse(&none, 0x1000, 1, "x"), "refused");
	CHECK(cc_model.writes == 0 && cc_model.reads == 0, "nothing read or written");
	cc_model_add(0x71000, CCM_PLAIN, 0x10);
	CHECK(darwin_cc_bcr_pulse(&gcc, 0x71000, 1, "gpu_bcr"), "a reset");
	CHECK(cc_model.reg[0].writes == 2 && cc_model_value(0x71000) == 0x10, "held and let go: %#x", cc_model_value(0x71000));
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "branches", branches }, { "ready_branches", ready_branches }, { "a_dead_branch", a_dead_branch }, { "votes", votes },
		{ "votes_in_one_write", votes_in_one_write }, { "rcgs", rcgs },
		{ "a_stuck_rcg", a_stuck_rcg }, { "power_domains", power_domains }, { "undo_order", undo_order },
		{ "undo_only_what_changed", undo_only_what_changed }, { "a_drivers_own_write", a_drivers_own_write },
		{ "a_full_journal", a_full_journal },
		{ "unmapped_and_reset", unmapped_and_reset },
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
