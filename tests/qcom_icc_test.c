/*
 * The SoC's bus votes as the drivers share them (bsd/dev/board/soc/qcom_icc.h), against a command database
 * built here (cmd_db_image.h) and the model of the sequencer's first slot set (rsc_model.h): a bus clock
 * manager found with its unit, width and domain; what parts need counted into its units as Linux's
 * bcm-voter.c counts it; the commands sorted by domain with each domain's commit; the memory's vote as
 * ddr.c casts it, and given back; a request with a manager that was not found never sent.
 *
 *   qcom_icc_test SCENARIO
 */
#include "fakekernel.h"
#include "rsc_model.h"

#define RSC             0x18200000u
#define TCS_OFFSET      0xd00u
#define TCS             (RSC + TCS_OFFSET)

/* (the sequencer's version, at its beginning, is the test's: 2; the rest is the slot set's) */
static uint32_t rd(vm_offset_t address) { return address == RSC ? 0x00020000u : rsc_model_rd(address); }
static void wr(vm_offset_t address, uint32_t value) { rsc_model_wr(address, value); }

#define KERNEL 1
#include "cmd_db_image.h"
#include "board/qcom_icc.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* whether what was said is that (each argument evaluated once: a send is made once) */
static bool
said_is(const char *said, const char *expected)
{
	return said != NULL && strcmp(said, expected) == 0;
}

/* struct bcm_db as the command database has it: unit, width, vcd, reserved (packed, little-endian) */
static const uint8_t mc0_aux[8] = { 0xe8, 0x03, 0, 0, 4, 0, 0, 0 };     /* unit 1000, width 4, domain 0 */
static const uint8_t sh0_aux[8] = { 0xe8, 0x03, 0, 0, 16, 0, 1, 0 };    /* width 16, domain 1 */
static const uint8_t cn0_aux[8] = { 0xe8, 0x03, 0, 0, 4, 0, 1, 0 };     /* domain 1 */
static const uint8_t acv_aux[8] = { 0x01, 0, 0, 0, 1, 0, 10, 0 };       /* unit 1, width 1, domain 10 */
static const uint8_t bad_aux[8] = { 0, 0, 0, 0, 4, 0, 2, 0 };           /* no unit */

static void
phone(void)
{
	static const struct resource buses[] = {
		{ "MC0", 0x50000, mc0_aux, 8 }, { "SH0", 0x50004, sh0_aux, 8 }, { "ACV", 0x50088, acv_aux, 8 },
		{ "CN0", 0x5006c, cn0_aux, 8 }, { "QUP0", 0x50070, NULL, 0 }, { "NOUNIT", 0x50074, bad_aux, 8 },
		{ "SHORT", 0x50078, mc0_aux, 6 },
	};
	static const struct resource regulators[] = { { "ldoc2", 0x41100, NULL, 0 } };

	empty();
	slave(0, CMD_DB_VRM, regulators, 1);
	slave(1, CMD_DB_BCM, buses, 7);
	memset(&rsc, 0, sizeof(rsc));
	rsc.base = TCS;
	fake_delay_divisor = 20;
}

/* a command: commit, valid, x and y of 14 bits; nothing asked is no request (valid clear) */
static void
encoding(void)
{
	CHECK(BCM_TCS_CMD(true, 0x3fff, 0x3fff) == 0x6fffffffu, "the most: %#x", BCM_TCS_CMD(true, 0x3fff, 0x3fff));
	CHECK(BCM_TCS_CMD(true, 0, 8) == (BCM_TCS_CMD_COMMIT | BCM_TCS_CMD_VALID | 8), "ACV's mask as y: %#x", BCM_TCS_CMD(true, 0, 8));
	CHECK(BCM_TCS_CMD(true, 0, 0) == BCM_TCS_CMD_COMMIT, "nothing: commit only, no request");
	CHECK(BCM_TCS_CMD(false, 2, 3) == (BCM_TCS_CMD_VALID | 2u << 14 | 3), "without the commit: %#x", BCM_TCS_CMD(false, 2, 3));
}

/* a manager with its own data; one without it, one without a unit, a resource of another kind: refused */
static void
found(void)
{
	struct darwin_icc_bcm b = { 0 };

	phone();
	CHECK(darwin_icc_find(&b, DB, SIZE, "MC0", 0) && b.address == 0x50000 && b.unit == 1000 && b.width == 4 && b.vcd == 0,
	    "MC0: %#x, unit %u, width %u, domain %u", b.address, b.unit, b.width, b.vcd);
	CHECK(darwin_icc_find(&b, DB, SIZE, "ACV", 8) && b.vcd == 10 && b.enable_mask == 8, "ACV, by its mask");
	CHECK(!darwin_icc_find(&b, DB, SIZE, "QUP0", 0) && b.address == 0, "no data of its own");
	CHECK(!darwin_icc_find(&b, DB, SIZE, "NOUNIT", 0) && b.address == 0, "no unit");
	CHECK(!darwin_icc_find(&b, DB, SIZE, "SHORT", 0) && b.address == 0, "data too short to hold its domain");
	CHECK(!darwin_icc_find(&b, DB, SIZE, "ldoc2", 0), "a regulator is no bus clock manager");
	CHECK(!darwin_icc_find(&b, DB, SIZE, "MC9", 0), "none of that name");
	CHECK(canary_whole(), "nothing read past the database");
}

/* what parts need, counted into the manager's units as bcm_aggregate() counts it */
static void
aggregate(void)
{
	struct darwin_icc_bcm mc0 = { 0 }, acv = { 0 };
	const struct darwin_icc_demand gpu = { .avg_kbps = 4000, .peak_kbps = 8000, .buswidth = 4, .channels = 2 };
	const struct darwin_icc_demand two[2] = { { .avg_kbps = 1000, .peak_kbps = 12000, .buswidth = 4, .channels = 1 }, gpu };
	const struct darwin_icc_demand tiny = { .avg_kbps = 1, .peak_kbps = 1, .buswidth = 32, .channels = 1 };
	const struct darwin_icc_demand huge = { .avg_kbps = 1ull << 40, .peak_kbps = 1ull << 40, .buswidth = 4, .channels = 1 };
	const struct darwin_icc_demand none = { .buswidth = 4, .channels = 1 };
	const struct darwin_icc_demand peak_only = { .peak_kbps = 1, .buswidth = 4, .channels = 1 };

	phone();
	CHECK(darwin_icc_find(&mc0, DB, SIZE, "MC0", 0) && darwin_icc_find(&acv, DB, SIZE, "ACV", 8), "found");
	darwin_icc_aggregate(&mc0, &gpu, 1);
	CHECK(mc0.x == 2000 && mc0.y == 8000, "average over the channels, peak over the bus: %u %u", mc0.x, mc0.y);
	darwin_icc_aggregate(&mc0, two, 2);
	CHECK(mc0.x == 2000 && mc0.y == 12000, "the largest of each: %u %u", mc0.x, mc0.y);
	darwin_icc_aggregate(&mc0, &tiny, 1);
	CHECK(mc0.x == 1 && mc0.y == 1, "a small demand is not lost: %u %u", mc0.x, mc0.y);
	darwin_icc_aggregate(&mc0, &huge, 1);
	CHECK(mc0.x == 0x3fff && mc0.y == 0x3fff, "14 bits at most: %#x %#x", mc0.x, mc0.y);
	darwin_icc_aggregate(&mc0, &none, 1);
	CHECK(mc0.x == 0 && mc0.y == 0, "nothing needed: nothing");
	mc0.keepalive = true;
	darwin_icc_aggregate(&mc0, &none, 1);
	CHECK(mc0.x == 1 && mc0.y == 1, "kept alive: 1");
	darwin_icc_aggregate(&acv, &gpu, 1);
	CHECK(acv.x == 0 && acv.y == 8, "by its mask: %u %u", acv.x, acv.y);
	darwin_icc_aggregate(&acv, &peak_only, 1);
	CHECK(acv.x == 0 && acv.y == 8, "by its mask, a peak alone: %u %u", acv.x, acv.y);
	darwin_icc_aggregate(&acv, &none, 1);
	CHECK(acv.x == 0 && acv.y == 0, "by its mask, nothing needed: %u %u", acv.x, acv.y);
	acv.keepalive = true;
	darwin_icc_aggregate(&acv, &none, 1);
	CHECK(acv.x == 8 && acv.y == 8, "by its mask, kept alive: the mask in both: %u %u", acv.x, acv.y);
}

/* the commands sorted by domain, each domain's last with its commit; the caller's order within a domain */
static void
domains(void)
{
	struct darwin_icc_bcm mc0 = { 0 }, sh0 = { 0 }, cn0 = { 0 }, acv = { 0 };
	struct darwin_icc_bcm *list[4] = { &acv, &sh0, &mc0, &cn0 };
	uint32_t address[16], data[16];
	unsigned order[16];

	phone();
	CHECK(darwin_icc_find(&mc0, DB, SIZE, "MC0", 0) && darwin_icc_find(&sh0, DB, SIZE, "SH0", 0) &&
	    darwin_icc_find(&cn0, DB, SIZE, "CN0", 0) && darwin_icc_find(&acv, DB, SIZE, "ACV", 8), "found");
	darwin_icc_raw(&mc0, 5, 6);
	darwin_icc_raw(&sh0, 7, 8);
	darwin_icc_raw(&cn0, 0, 0);
	darwin_icc_raw(&acv, 0, 8);
	CHECK(darwin_icc_commands(list, 4, address, data, order) == 4, "four commands");
	CHECK(address[0] == 0x50000 && address[1] == 0x50004 && address[2] == 0x5006c && address[3] == 0x50088,
	    "MC0, SH0, CN0, ACV: %#x %#x %#x %#x", address[0], address[1], address[2], address[3]);
	CHECK(order[0] == 2 && order[1] == 1 && order[2] == 3 && order[3] == 0, "which each is: %u %u %u %u", order[0], order[1], order[2],
	    order[3]);
	CHECK(data[0] == BCM_TCS_CMD(true, 5, 6) && data[1] == BCM_TCS_CMD(false, 7, 8) && data[2] == BCM_TCS_CMD_COMMIT &&
	    data[3] == BCM_TCS_CMD(true, 0, 8), "commit after MC0, after CN0 (SH0's domain), after ACV: %#x %#x %#x %#x", data[0], data[1],
	    data[2], data[3]);
	CHECK(darwin_icc_commands(list, 17, address, data, order) == 0, "more than a request holds: none");
}

/*
 * The memory's vote as ddr.c casts it -- the most on MC0 and SH0, ACV's bit for this processor -- the
 * same commands; given back (no request on MC0 and SH0), and nothing held to be voted then
 */
static void
memory_vote(void)
{
	struct darwin_icc_bcm mc0 = { 0 }, sh0 = { 0 }, acv = { 0 };
	struct darwin_icc_bcm *list[3] = { &mc0, &sh0, &acv };

	phone();
	CHECK(darwin_icc_find(&mc0, DB, SIZE, "MC0", 0) && darwin_icc_find(&sh0, DB, SIZE, "SH0", 0) &&
	    darwin_icc_find(&acv, DB, SIZE, "ACV", 8), "found");
	darwin_icc_raw(&mc0, 0x3fff, 0x3fff);
	darwin_icc_raw(&sh0, 0x10000, 0x10000);         /* (clamped) */
	darwin_icc_raw(&acv, 0, 8);
	CHECK(darwin_icc_send(RSC, TCS_OFFSET, list, 3) == NULL, "done");
	CHECK(rsc.triggers == 1 && rsc.sends == 3, "one request of three");
	CHECK(rsc.sent[0].address == 0x50000 && rsc.sent[0].data == 0x6fffffffu && rsc.sent[1].address == 0x50004 &&
	    rsc.sent[1].data == 0x6fffffffu && rsc.sent[2].address == 0x50088 && rsc.sent[2].data == 0x60000008u,
	    "as ddr.c: %#x=%#x %#x=%#x %#x=%#x", rsc.sent[0].address, rsc.sent[0].data, rsc.sent[1].address, rsc.sent[1].data,
	    rsc.sent[2].address, rsc.sent[2].data);
	CHECK(mc0.voted && sh0.voted && acv.voted, "all three voted");
	darwin_icc_raw(&mc0, 0, 0);
	darwin_icc_raw(&sh0, 0, 0);
	CHECK(darwin_icc_send(RSC, TCS_OFFSET, list, 2) == NULL, "given back");
	CHECK(rsc.sends == 5 && rsc.sent[3].data == BCM_TCS_CMD_COMMIT && rsc.sent[4].data == BCM_TCS_CMD_COMMIT, "no request: %#x %#x",
	    rsc.sent[3].data, rsc.sent[4].data);
	CHECK(!mc0.voted && !sh0.voted && acv.voted, "MC0 and SH0 no longer voted, ACV still");
	CHECK(rsc.elsewhere == 0, "nothing touched outside the slot set");
}

/*
 * A manager that was not found refuses the request, nothing sent; one unanswered is held to be voted
 * until RPMh says its withdrawal is done; a busy slot set sends nothing, and nothing is voted
 */
static void
refused_unanswered_busy(void)
{
	struct darwin_icc_bcm mc0 = { 0 }, missing = { 0 };
	struct darwin_icc_bcm *list[2] = { &mc0, &missing };

	phone();
	CHECK(darwin_icc_find(&mc0, DB, SIZE, "MC0", 0) && !darwin_icc_find(&missing, DB, SIZE, "MC9", 0), "one found, one not");
	darwin_icc_raw(&mc0, 100, 100);
	CHECK(said_is(darwin_icc_send(RSC, TCS_OFFSET, list, 2), ICC_SAYS_REFUSED), "refused");
	CHECK(rsc.writes == 0 && rsc.triggers == 0 && !mc0.voted, "nothing sent, nothing voted");
	CHECK(said_is(darwin_icc_send(RSC, TCS_OFFSET, list, 0), RPMH_SAYS_NOT_ONE), "no manager: no request");

	rsc.deaf = true;
	CHECK(said_is(darwin_icc_send(RSC, TCS_OFFSET, list, 1), RPMH_SAYS_NO_ANSWER) && mc0.voted, "unanswered: held to be voted");
	darwin_icc_raw(&mc0, 0, 0);
	CHECK(said_is(darwin_icc_send(RSC, TCS_OFFSET, list, 1), RPMH_SAYS_NO_ANSWER) && mc0.voted, "its withdrawal unanswered: still");
	rsc.deaf = false;
	CHECK(darwin_icc_send(RSC, TCS_OFFSET, list, 1) == NULL && !mc0.voted, "withdrawn");

	rsc.busy = true;
	rsc.writes = rsc.triggers = 0;
	darwin_icc_raw(&mc0, 100, 100);
	CHECK(said_is(darwin_icc_send(RSC, TCS_OFFSET, list, 1), RPMH_SAYS_BUSY) && !mc0.voted, "busy: not voted");
	CHECK(rsc.writes == 0 && rsc.triggers == 0, "nothing written");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "encoding", encoding }, { "found", found }, { "aggregate", aggregate }, { "domains", domains },
		{ "memory_vote", memory_vote }, { "refused_unanswered_busy", refused_unanswered_busy },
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
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
