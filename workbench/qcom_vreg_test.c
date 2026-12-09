/*
 * The SoC's supplies through RPMh as the drivers share them (drivers/board/qcom_vreg.h), against a
 * command database built here (cmd_db_image.h) and the model of the sequencer's first slot set
 * (rsc_model.h): a regulator on at a voltage of its range and given back, a rail at the place of its
 * level, a request with one refused write in it never sent, and what is held to be voted for when RPMh
 * does not answer, or the slot set is busy.
 *
 *   qcom_vreg_test SCENARIO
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
#include "board/qcom_vreg.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static const uint16_t cx_levels[] = { 0, 16, 48, 64, 128, 192, 256, 320, 384, 416, 0, 0, 0, 0, 0, 0 };
static const uint16_t mx_levels[] = { 16, 48, 64, 128, 192, 256, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
static struct hakios_vreg_request request;

/* whether what was said is that (each argument evaluated once: a send is made once) */
static bool
said_is(const char *said, const char *expected)
{
	return said != NULL && strcmp(said, expected) == 0;
}

/* a database as a boot loader leaves one, a sequencer idle */
static void
phone(void)
{
	static const struct resource rails[] = {
		{ "cx.lvl", 0x30000, cx_levels, sizeof(cx_levels) }, { "mx.lvl", 0x30010, mx_levels, sizeof(mx_levels) },
		{ "xo.lvl", 0x30080, NULL, 0 },
	};
	static const struct resource regulators[] = {
		{ "ldoc2", 0x41100, NULL, 0 }, { "ldoc7", 0x41600, NULL, 0 }, { "smpb1", 0x40000, NULL, 0 }, { "bobb1", 0x43000, NULL, 0 },
		{ "ldoc3", 0x41200, NULL, 0 }, { "ldoc4", 0x41300, NULL, 0 }, { "ldoc5", 0x41400, NULL, 0 },
	};
	static const struct resource buses[] = { { "MC0", 0x50000, NULL, 0 } };

	empty();
	slave(0, CMD_DB_ARC, rails, 3);
	slave(1, CMD_DB_VRM, regulators, 7);
	slave(2, CMD_DB_BCM, buses, 1);
	memset(&rsc, 0, sizeof(rsc));
	rsc.base = TCS;
	fake_delay_divisor = 20;
	memset(&request, 0, sizeof(request));
}

static void
nothing_sent(const char *why)
{
	CHECK(rsc.writes == 0 && rsc.triggers == 0, "%s: nothing written (%u) or sent (%u)", why, rsc.writes, rsc.triggers);
}

/* a regulator on at its voltage in high power mode: voltage, mode, enable in one request; given back, all three 0 */
static void
regulator(void)
{
	struct hakios_vreg io = { 0 };
	const struct hakios_vreg_range pldo = VREG_PMIC5_PLDO;

	phone();
	CHECK(hakios_vreg_find(&io, DB, SIZE, "ldoc2", CMD_DB_VRM) && io.address == 0x41100, "found: %#x", io.address);
	CHECK(hakios_vreg_on(&request, &io, 1800, PMIC5_LDO_MODE_HPM, &pldo), "asked for");
	CHECK(!io.voted, "not voted before it is sent");
	CHECK(hakios_vreg_send(RSC, TCS_OFFSET, &request) == NULL, "done");
	CHECK(rsc.triggers == 1 && rsc.sends == 3, "one request of three: %u, %u", rsc.triggers, rsc.sends);
	CHECK(rsc.sent[0].address == 0x41100 && rsc.sent[0].data == 1800 && rsc.sent[1].address == 0x41108 && rsc.sent[1].data == 7 &&
	    rsc.sent[2].address == 0x41104 && rsc.sent[2].data == 1, "voltage, mode, enable: %#x=%u %#x=%u %#x=%u", rsc.sent[0].address,
	    rsc.sent[0].data, rsc.sent[1].address, rsc.sent[1].data, rsc.sent[2].address, rsc.sent[2].data);
	CHECK(io.voted, "voted");
	CHECK(hakios_vreg_off(&request, &io) && hakios_vreg_send(RSC, TCS_OFFSET, &request) == NULL, "given back");
	CHECK(rsc.sends == 6 && rsc.sent[3].address == 0x41104 && rsc.sent[3].data == 0 && rsc.sent[4].data == 0 &&
	    rsc.sent[5].address == 0x41100 && rsc.sent[5].data == 0, "enable, mode, voltage to 0: %#x=%u ... %#x=%u", rsc.sent[3].address,
	    rsc.sent[3].data, rsc.sent[5].address, rsc.sent[5].data);
	CHECK(!io.voted, "no longer voted");
	CHECK(rsc.elsewhere == 0 && canary_whole(), "nothing touched outside");
}

/* a voltage between steps is rounded up to the next; one outside the regulator's range, or a mode there is not, is refused */
static void
out_of_range(void)
{
	struct hakios_vreg io = { 0 }, analog = { 0 };
	const struct hakios_vreg_range pldo = VREG_PMIC5_PLDO, nldo = VREG_PMIC5_NLDO;

	phone();
	CHECK(hakios_vreg_set_point(&pldo, 1850) == 1856, "1850 mV is 1856 on a step of 8: %u", hakios_vreg_set_point(&pldo, 1850));
	CHECK(hakios_vreg_set_point(&pldo, 1504) == 1504 && hakios_vreg_set_point(&pldo, 3544) == 3544, "both ends");
	CHECK(hakios_vreg_set_point(&pldo, 1503) == 0 && hakios_vreg_set_point(&pldo, 3545) == 0, "just past them: none");
	CHECK(hakios_vreg_set_point(&nldo, 1200) == 1200 && hakios_vreg_set_point(&nldo, 1800) == 0, "an NLDO's 1.2 V, not 1.8");
	CHECK(hakios_vreg_find(&io, DB, SIZE, "ldoc2", CMD_DB_VRM) && hakios_vreg_find(&analog, DB, SIZE, "ldoc7", CMD_DB_VRM), "found");
	CHECK(hakios_vreg_on(&request, &io, 1850, PMIC5_LDO_MODE_HPM, &pldo) && request.data[0] == 1856, "rounded up: %u",
	    request.data[0]);
	CHECK(!hakios_vreg_on(&request, &analog, 1200, PMIC5_LDO_MODE_HPM, &pldo), "1.2 V of a PLDO: refused");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), VREG_SAYS_REFUSED), "the whole request refused");
	nothing_sent("one refused write");
	CHECK(!io.voted && !analog.voted, "neither voted");
	CHECK(!hakios_vreg_on(&request, &io, 3600, PMIC5_LDO_MODE_HPM, &pldo), "3.6 V: refused");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), VREG_SAYS_REFUSED), "refused");
	CHECK(!hakios_vreg_on(&request, &io, 1800, 8, &pldo), "mode 8: refused");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), VREG_SAYS_REFUSED), "refused");
	CHECK(!hakios_vreg_on(&request, &io, 0, PMIC5_LDO_MODE_HPM, NULL), "0 mV, even without a range: refused");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), VREG_SAYS_REFUSED), "refused");
	nothing_sent("each refused");
	CHECK(hakios_vreg_on(&request, &io, 1850, PMIC5_LDO_MODE_HPM, NULL) && request.data[0] == 1850, "without a range: as asked");
}

/* a resource of another kind, or none, is not taken for a regulator or a rail; nothing is sent for one */
static void
wrong_kind(void)
{
	struct hakios_vreg v = { 0 };

	phone();
	CHECK(!hakios_vreg_find(&v, DB, SIZE, "cx.lvl", CMD_DB_VRM) && v.address == 0, "a rail is no regulator");
	CHECK(!hakios_vreg_find(&v, DB, SIZE, "ldoc2", CMD_DB_ARC) && v.address == 0, "a regulator is no rail");
	CHECK(!hakios_vreg_find(&v, DB, SIZE, "MC0", CMD_DB_VRM), "a bus clock manager is neither");
	CHECK(!hakios_vreg_find(&v, DB, SIZE, "ldoz9", CMD_DB_VRM), "one the database does not have");
	CHECK(!hakios_vreg_find(&v, DB, SIZE, "xo.lvl", CMD_DB_ARC), "a rail without levels");
	CHECK(!hakios_vreg_on(&request, &v, 1800, PMIC5_LDO_MODE_HPM, NULL), "a regulator not found: refused");
	CHECK(!hakios_vreg_level(&request, &v, RPMH_REGULATOR_LEVEL_SVS), "a rail not found: refused");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), VREG_SAYS_REFUSED), "not sent");
	image.header.magic[0] = 0;
	CHECK(!hakios_vreg_find(&v, DB, SIZE, "ldoc2", CMD_DB_VRM), "no database: nothing found");
	nothing_sent("nothing found");
	CHECK(canary_whole(), "nothing read past the database");
}

/*
 * Rails by level: the place of the first level at or above the one asked, CX and MX in one request
 * (the camera's SVS and SVS_L1); one past the rail's top refused (or, clamped, its top); given back at
 * their first place.
 */
static void
rails(void)
{
	struct hakios_vreg cx = { 0 }, mx = { 0 };

	phone();
	CHECK(hakios_vreg_find(&cx, DB, SIZE, "cx.lvl", CMD_DB_ARC) && cx.level_count == 10, "CX: %u levels", cx.level_count);
	CHECK(hakios_vreg_find(&mx, DB, SIZE, "mx.lvl", CMD_DB_ARC) && mx.level_count == 6, "MX: %u levels", mx.level_count);
	CHECK(hakios_vreg_level_index(&cx, RPMH_REGULATOR_LEVEL_SVS, false) == 4, "SVS is CX's fifth: %d",
	    hakios_vreg_level_index(&cx, RPMH_REGULATOR_LEVEL_SVS, false));
	CHECK(hakios_vreg_level_index(&cx, 100, false) == 4, "100 is asked for as the next above, SVS");
	CHECK(hakios_vreg_level_index(&cx, 0, false) == 0, "0 is the first");
	CHECK(hakios_vreg_level_index(&mx, RPMH_REGULATOR_LEVEL_TURBO, false) == -1, "TURBO: MX has none");
	CHECK(hakios_vreg_level_index(&mx, RPMH_REGULATOR_LEVEL_TURBO, true) == 5, "clamped, its top");
	CHECK(hakios_vreg_level(&request, &cx, RPMH_REGULATOR_LEVEL_SVS) && hakios_vreg_level(&request, &mx, RPMH_REGULATOR_LEVEL_SVS_L1),
	    "asked for");
	CHECK(hakios_vreg_send(RSC, TCS_OFFSET, &request) == NULL && rsc.sends == 2, "one request of two");
	CHECK(rsc.sent[0].address == 0x30000 && rsc.sent[0].data == 4 && rsc.sent[1].address == 0x30010 && rsc.sent[1].data == 4,
	    "CX place %u, MX place %u", rsc.sent[0].data, rsc.sent[1].data);
	CHECK(cx.voted && mx.voted, "both voted");
	CHECK(!hakios_vreg_level(&request, &mx, RPMH_REGULATOR_LEVEL_TURBO), "MX at TURBO: refused");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), VREG_SAYS_REFUSED) && rsc.triggers == 1, "and not sent");
	CHECK(hakios_vreg_off(&request, &cx) && hakios_vreg_off(&request, &mx) && hakios_vreg_send(RSC, TCS_OFFSET, &request) == NULL,
	    "given back");
	CHECK(rsc.sends == 4 && rsc.sent[2].data == 0 && rsc.sent[3].data == 0 && !cx.voted && !mx.voted, "both at their first place");
}

/*
 * RPMh does not answer: the vote counts as cast (it may be in force) and is not taken as withdrawn
 * until RPMh says so; a busy slot set sends nothing, and nothing counts as cast.
 */
static void
no_answer_and_busy(void)
{
	struct hakios_vreg io = { 0 }, analog = { 0 };

	phone();
	CHECK(hakios_vreg_find(&io, DB, SIZE, "ldoc2", CMD_DB_VRM) && hakios_vreg_find(&analog, DB, SIZE, "ldoc7", CMD_DB_VRM), "found");
	rsc.deaf = true;
	CHECK(hakios_vreg_on(&request, &io, 1800, PMIC5_LDO_MODE_HPM, NULL), "asked");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), RPMH_SAYS_NO_ANSWER), "no answer");
	CHECK(io.voted, "held to be voted all the same");
	CHECK(hakios_vreg_off(&request, &io) && said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), RPMH_SAYS_NO_ANSWER), "given back, unanswered");
	CHECK(io.voted, "still held to be voted: to be given back again");
	rsc.deaf = false;
	CHECK(hakios_vreg_off(&request, &io) && hakios_vreg_send(RSC, TCS_OFFSET, &request) == NULL && !io.voted, "given back");

	rsc.busy = true;
	rsc.writes = 0;
	rsc.triggers = 0;
	CHECK(hakios_vreg_on(&request, &analog, 3300, PMIC5_LDO_MODE_HPM, NULL), "asked");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), RPMH_SAYS_BUSY), "busy");
	CHECK(!analog.voted, "not voted");
	nothing_sent("a busy slot set");
	CHECK(request.count == 0, "the request emptied after it was sent or not");
}

/* a request of more than sixteen writes is refused whole; a supply never voted for adds nothing to give back */
static void
too_many_and_nothing(void)
{
	static const char *names[] = { "ldoc2", "ldoc7", "smpb1", "bobb1", "ldoc3", "ldoc4" };
	struct hakios_vreg v[6];
	bool all = true;

	phone();
	memset(v, 0, sizeof(v));
	for (unsigned i = 0; i < 6; i++) {
		CHECK(hakios_vreg_find(&v[i], DB, SIZE, names[i], CMD_DB_VRM), "%s found", names[i]);
	}
	for (unsigned i = 0; i < 6; i++) {
		all = hakios_vreg_on(&request, &v[i], 1800, PMIC5_LDO_MODE_HPM, NULL) && all;
	}
	CHECK(!all, "the sixth supply's writes do not fit");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), VREG_SAYS_REFUSED), "refused whole");
	nothing_sent("seventeen writes and more");
	CHECK(hakios_vreg_off(&request, &v[0]) && request.count == 0, "never voted: nothing to give back");
	CHECK(said_is(hakios_vreg_send(RSC, TCS_OFFSET, &request), RPMH_SAYS_NOT_ONE), "an empty request is none");
	nothing_sent("an empty request");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "regulator", regulator }, { "out_of_range", out_of_range }, { "wrong_kind", wrong_kind }, { "rails", rails },
		{ "no_answer_and_busy", no_answer_and_busy }, { "too_many_and_nothing", too_many_and_nothing },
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
