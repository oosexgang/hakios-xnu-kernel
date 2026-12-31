/*
 * Where the camera driver (bsd/dev/board/media/camera.c) takes its sensors from. The driver is
 * compiled as it is into a host program; nothing of the cameras is modelled. What is tested: each sensor
 * the driver works on is put together from the board's camera { } and its sensor@N nodes, with its chip's
 * ways and the SoC's clock registers for its MCLK and CSI receiver; for the test phone that has the first
 * phone's cameras that is, field for field, the table the driver used to carry; and a board that names a
 * chip or a clock the driver does not know, or no sensor, is refused with the reason; and the clocks' rates
 * and dividers the driver works out of the SoC file's PLL configurations are the ones it had written in.
 * Besides: the PM8008i's registers a write may reach (its chip enable, the sensor's own LDOs' set point, mode
 * and enable, nothing else), and none of an LDO it has not; a sensor's table (RWCTAB02) taken only when it is whole;
 * a CSIPHY past the fourth mapped where it is; the camera's votes to RPMh (the rails, the lens motor's supply)
 * given back also when RPMh did not answer, until it does; a mode past what the sessions take refused; and the
 * places of the frames for Darwin, of which one a reader holds is never the IFE's.
 *
 *   camera_wiring_test SCENARIO
 */
#include "fakekernel.h"

extern char log_text[];

/* (the PMIC arbiter, for the scenarios of the PM8008i's reset GPIO; the others read and write no register) */
#include "spmi_model.h"

static struct spmi_peripheral pgpio_model;
static bool arbiter;
static unsigned accesses;

/* (and camcc, for the scenarios of its registers: memory that keeps what is written, but at one offset) */
#define CAMCC_AT        0x30000000ul
static uint32_t camcc_memory[0x10000 / 4];
static unsigned camcc_writes;
static long camcc_deaf = -1;
static long camcc_garbled = -1;         /* (a register that keeps the next write with bit 8 turned over) */
/*
 * (and, for the scenarios of the MCLK, a camcc that answers: the MCLK RCG's update taken at once, what it takes
 * kept -- its configuration, M, N and D as they are at the update --, the branch running while enabled, PLL2 locked)
 */
static long mclk_cmd_at = -1, mclk_cbcr_at = -1, pll2_mode_at = -1;
static uint32_t mclk_taken[4];

static bool
in_camcc(vm_offset_t address)
{
	return address >= CAMCC_AT && address < CAMCC_AT + sizeof(camcc_memory);
}

/*
 * (and RPMh's sequencer, for the scenarios of the camera's votes: the TCS they go through, the first, which
 * a trigger sends and RPMh answers in the interrupt status, unless it is deaf; or busy, never idle)
 */
#define RSC_AT          0x18220000ul
static uint32_t rsc_memory[0x10000 / 4];
static uint32_t rsc_tcs_at;             /* the board's rpmh { } tcs_offset */
static bool rpmh_deaf, rpmh_busy;
static struct { uint32_t address, value; } rpmh_sent[32];
static unsigned rpmh_sends, rpmh_triggers;

static bool
in_rsc(vm_offset_t address)
{
	return address >= RSC_AT && address < RSC_AT + sizeof(rsc_memory);
}

static uint32_t
rsc_rd(uint32_t at)
{
	return at == rsc_tcs_at + 0x18 ? !rpmh_busy : rsc_memory[at / 4];
}

static void
rsc_wr(uint32_t at, uint32_t value)
{
	uint32_t was = rsc_memory[at / 4];

	if (at == rsc_tcs_at + 0x08) {
		rsc_memory[(rsc_tcs_at + 0x04) / 4] &= ~value;          /* the interrupts cleared */
		return;
	}
	rsc_memory[at / 4] = value;
	if (at == rsc_tcs_at + 0x14 && !(was & 1u << 24) && (value & 1u << 24) && (value & 1u << 16)) {
		rpmh_triggers++;
		for (unsigned c = 0; c < 16; c++) {
			if ((rsc_memory[(rsc_tcs_at + 0x1c) / 4] >> c & 1) && rpmh_sends < 32) {
				rpmh_sent[rpmh_sends].address = rsc_memory[(rsc_tcs_at + 0x30 + 20 * c + 4) / 4];
				rpmh_sent[rpmh_sends++].value = rsc_memory[(rsc_tcs_at + 0x30 + 20 * c + 8) / 4];
			}
		}
		if (!rpmh_deaf) {
			rsc_memory[(rsc_tcs_at + 0x04) / 4] |= 1;
		}
	}
}

uint32_t
darwin_test_rd(vm_offset_t address)
{
	accesses++;
	if (in_camcc(address)) {
		long at = (long)(address - CAMCC_AT);
		uint32_t v = camcc_memory[at / 4];

		if (at == mclk_cbcr_at) {
			return v & 1 ? v & ~(1u << 31) : v | 1u << 31;
		}
		return at == pll2_mode_at ? v | 1u << 31 | 1u << 29 : v;
	}
	if (in_rsc(address)) {
		return rsc_rd((uint32_t)(address - RSC_AT));
	}
	return arbiter ? spmi_model_rd(address) : 0;
}

void
darwin_test_wr(vm_offset_t address, uint32_t value)
{
	accesses++;
	if (in_rsc(address)) {
		rsc_wr((uint32_t)(address - RSC_AT), value);
		return;
	}
	if (in_camcc(address)) {
		camcc_writes++;
		if ((long)(address - CAMCC_AT) == mclk_cmd_at && (value & 1)) {
			for (unsigned r = 0; r < 4; r++) {
				mclk_taken[r] = camcc_memory[(address - CAMCC_AT) / 4 + 1 + r];
			}
			value &= ~1u;
		}
		if ((long)(address - CAMCC_AT) == camcc_garbled) {
			value ^= 1u << 8;
			camcc_garbled = -1;
		}
		if ((long)(address - CAMCC_AT) != camcc_deaf) {
			camcc_memory[(address - CAMCC_AT) / 4] = value;
		}
		return;
	}
	if (arbiter) {
		spmi_model_wr(address, value);
	}
}
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
static vm_offset_t memory_at(vm_offset_t phys);
vm_offset_t ml_io_map_unmappable(vm_offset_t phys, vm_size_t size __unused, unsigned int flags __unused) { return memory_at(phys); }
uint64_t kvtophys(vm_offset_t va) { return va; }
int kmem_alloc(void *map __unused, vm_offset_t *address __unused, vm_size_t size __unused, int flags __unused,
    int tag __unused) { return 1; }
void kmem_free(void *map __unused, vm_offset_t address __unused, vm_size_t size __unused) { }
/* the small image's files: none, but for a sensor's table a scenario makes (camera_table) */
static const uint8_t *table_file;
static uint64_t table_size;
const uint8_t *
darwin_image_file(const char *dir __unused, const char *name __unused, uint64_t *size, int *disk __unused)
{
	*size = table_size;
	return table_file;
}
void darwin_spmi_lock(void) { }
void darwin_spmi_unlock(void) { }

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#include "board/board.c"
#include "board/soc.c"
#include "board/smmu_space.c"
#include "board/camera.c"
#include "board/camera_darwin.c"
#include "board/camera_csiphy.c"
#include "board/camera_sensor.c"
#include "board/camera_capture.c"
#include "board/camera_clock.c"
#include "board/camera_power.c"
#undef printf
#include "cmd_db_image.h"               /* (the command database the votes are looked up in) */
/* (the command database is memory, mapped as such: the image, wherever the board has it) */
static vm_offset_t
memory_at(vm_offset_t phys)
{
	return phys == darwin_board()->rpmh.cmd_db ? (vm_offset_t)DB : phys;
}

uint64_t loader_recording[3];          /* (the loader's, where the driver says which memory holds a recording) */

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

/* the table the driver carried before its sensors were the board's (phone-video has those cameras) */
static const struct {
	const char *name, *tab, *bus_name, *chip;
	unsigned sda, scl, reset, mclk_pin, csiphy;
	uint32_t mclk_cmd, mclk_cbcr, phy_cbcr, timer_cmd, timer_cbcr;
	uint8_t regs, bayer, pattern_bayer;
	uint16_t gain_unity, gain_max;
	struct darwin_camera_supply vana, vdig, vio;
	bool focus_motor, exposure;
} before[] = {
	{ "macro (OV02B10)", "camera-ov02b10.tab", "CCI 1 master 0", "OV02B10", 73, 74, 77, 66, 2, 0xe038, 0xe050, 0xe110, 0xe0f4,
	  0xe10c, CAMERA_REGS_OV_PAGED, 3, 2, 16, 0xf8, { 1, 7, 2800, 0, 0 }, { 1, 6, 1800, 0, 0 }, { 0, 0, 0, 0, 0 }, false, true },
	{ "wide (S5KHM2SD)", "camera-s5khm2sd.tab", "CCI 0 master 1", "S5KHM2SD", 71, 72, 21, 65, 1, 0xe01c, 0xe034, 0xe0ec, 0xe0d0,
	  0xe0e8, CAMERA_REGS_SMIA, 1, 2, 32, 0x800, { 2, 0, 2800, 106, 135 }, { 1, 1, 1000, 0, 0 }, { 1, 5, 1800, 0, 0 }, true, true },
	{ "front (OV16A1Q)", "camera-ov16a1q.tab", "CCI 0 master 0", "OV16A1Q", 69, 70, 20, 64, 0, 0xe000, 0xe018, 0xe0c8, 0xe0ac,
	  0xe0c4, CAMERA_REGS_OV16, 3, 0, 0x100, 0xf80, { 1, 3, 2800, 0, 0 }, { 1, 2, 1200, 0, 0 }, { 1, 5, 1800, 0, 0 }, false,
	  false },
	{ "ultra-wide (S5K4H7)", "camera-s5k4h7.tab", "CCI 1 master 1", "S5K4H7", 75, 76, 78, 67, 3, 0xe054, 0xe06c, 0xe138, 0xe11c,
	  0xe134, CAMERA_REGS_SMIA, 1, 2, 32, 0x200, { 1, 4, 2800, 0, 0 }, { 2, 0, 1200, 108, 135 }, { 1, 5, 1800, 0, 0 }, false,
	  false },
};

static bool
same_supply(const struct darwin_camera_supply *a, const struct darwin_camera_supply *b)
{
	return a->kind == b->kind && a->ldo == b->ldo && a->mv == b->mv && a->gpio == b->gpio && a->ramp_us == b->ramp_us;
}

/* the board, to be changed for a scenario: a copy of its row, which darwin_board() answers with from now on */
static struct darwin_board *
board_to_change(void)
{
	static struct darwin_board copy;

	copy = *darwin_board();
	found = &copy;
	return &copy;
}

/* ---- scenarios ---------------------------------------------------------------------------------------- */

/* the four sensors of the test phone, as the driver had them in its own table */
static void
as_before(void)
{
	CHECK(camera_sensors_from_board(), "taken: %s", log_text);
	CHECK(camera_sensor_count == 4, "four sensors: %u", camera_sensor_count);
	for (unsigned i = 0; i < 4 && i < camera_sensor_count; i++) {
		const struct camera_sensor_hw *s = &camera_sensors[i];

		CHECK(strcmp(s->name, before[i].name) == 0 && strcmp(s->tab, before[i].tab) == 0 &&
		    strcmp(s->bus_name, before[i].bus_name) == 0 &&
		    strcmp(s->chip, before[i].chip) == 0, "%u: %s, %s, %s, %s", i, s->name, s->tab, s->bus_name, s->chip);
		CHECK(s->sda == before[i].sda && s->scl == before[i].scl && s->reset == before[i].reset &&
		    s->mclk_pin == before[i].mclk_pin &&
		    s->csiphy == before[i].csiphy, "%u: pins %u %u %u %u, csiphy %u", i, s->sda, s->scl, s->reset, s->mclk_pin,
		    s->csiphy);
		CHECK(s->mclk_cmd == before[i].mclk_cmd && s->mclk_cbcr == before[i].mclk_cbcr && s->phy_cbcr == before[i].phy_cbcr &&
		    s->timer_cmd == before[i].timer_cmd && s->timer_cbcr == before[i].timer_cbcr, "%u: clocks %#x %#x %#x %#x %#x", i,
		    s->mclk_cmd, s->mclk_cbcr, s->phy_cbcr, s->timer_cmd, s->timer_cbcr);
		CHECK(s->regs == before[i].regs && s->bayer == before[i].bayer && s->pattern_bayer == before[i].pattern_bayer &&
		    s->gain_unity == before[i].gain_unity && s->gain_max == before[i].gain_max, "%u: its chip's ways", i);
		CHECK(same_supply(&s->vana, &before[i].vana) && same_supply(&s->vdig, &before[i].vdig) &&
		    same_supply(&s->vio, &before[i].vio),
		    "%u: supplies", i);
		CHECK(s->focus_motor == before[i].focus_motor && s->exposure == before[i].exposure, "%u: focus %d, exposure %d", i,
		    s->focus_motor, s->exposure);
	}
	CHECK(darwin_board()->cameras.test_sensor == 0 && darwin_board()->cameras.darwin_sensor == 1,
	    "the macro tested, the wide for Darwin");
	CHECK(darwin_board()->cameras.darwin_front == 2, "the front one as Darwin's front camera: %u",
	    darwin_board()->cameras.darwin_front);
	for (unsigned i = 0; i < 4; i++) {
		CHECK(darwin_board()->cameras.sensors[i].upside_down == (i == 2), "%u: upside down only the front one", i);
	}
	CHECK(strcmp(darwin_board()->cameras.sensors[1].focus_supply, "ldoc9") == 0 &&
	    darwin_board()->cameras.sensors[1].focus_mv == 2800,
	    "the wide one's lens motor supply");
	CHECK(accesses == 0, "no register touched: %u", accesses);
	camera_select_sensor(2);
	CHECK(camera_hw == &camera_sensors[2] && camera_cci_bus.pins.sda == 69 && camera_cci_bus.pins.scl == 70 &&
	    strcmp(camera_cci_bus.name, "CCI 0 master 0") == 0,
	    "a sensor chosen is the bus the driver talks on");
}

/* a chip the driver does not know: refused, and said which */
static void
unknown_chip(void)
{
	board_to_change()->cameras.sensors[2].chip = "IMX766";
	CHECK(!camera_sensors_from_board(), "refused");
	CHECK(logged("the board's front camera is IMX766, which this driver does not know"), "said: %s", log_text);
}

/* an MCLK or a CSI receiver the SoC has not: refused */
static void
no_such_clock(void)
{
	board_to_change()->cameras.sensors[0].mclk = 4;
	CHECK(!camera_sensors_from_board(), "refused");
	CHECK(logged("the board's macro camera is on an MCLK or a CSIPHY the SoC has not"), "said: %s", log_text);
}

/* the clocks of the SoC file's PLL configurations: the rates, dividers and sources the driver had written in */
static void
clock_plan(void)
{
	static const uint32_t dividers[] = { 14, 7, 2, 3, 2, 1 }, sources[] = { 2, 2, 2, 2, 2, 3 };
	struct darwin_board *board;

	CHECK(pll0_khz() == 1200000 && pll0_output_khz(false) == 600000 && pll0_output_khz(true) == 400000,
	    "PLL0 %u kHz, even %u, odd %u", pll0_khz(), pll0_output_khz(false), pll0_output_khz(true));
	CHECK(pll2_khz() == 1440000 && mclk_24mhz_n() == 6, "PLL2 %u kHz, MCLK n %u", pll2_khz(), mclk_24mhz_n());
	CHECK(rcg_plan(), "planned: %s", log_text);
	for (unsigned i = 0; i < sizeof(rcgs) / sizeof(rcgs[0]); i++) {
		CHECK(rcgs[i].divider == dividers[i] && rcgs[i].source == sources[i], "%s: source %u, divider %u", rcgs[i].name,
		    rcgs[i].source, rcgs[i].divider);
	}
	CHECK(accesses == 0, "no register touched: %u", accesses);
	/* a PLL0 that makes none of those rates, and a PLL2 that makes no 24 MHz: refused, with the rate */
	board = board_to_change();
	board->camera.pll0_config[0] = 0x30;
	board->camera.pll0_config[2] = 0;
	CHECK(!rcg_plan() && logged("slow_ahb at 80000 kHz is no whole number of halves of PLL0's even output (460800 kHz)"),
	    "refused: %s", log_text);
	board->camera.pll2_config[0] = 0x4c;
	CHECK(mclk_24mhz_n() == 0 && logged("PLL2 at 1459200 kHz"), "refused: %s", log_text);
}

/* camera { } without a sensor: nothing to work on, and said so */
static void
no_sensor(void)
{
	board_to_change()->cameras.sensor_count = 0;
	CHECK(!camera_sensors_from_board() && camera_sensor_count == 0, "refused");
	CHECK(logged("the board's camera { } names no sensor"), "said: %s", log_text);
}

/* ---- the PM8008i's reset: a GPIO of a PMIC, behind the arbiter --------------------------------------------- */

/* the arbiter where the SoC file has it, the GPIO on channel 4 (another system's) and channel 9 (this one's) */
static void
arbiter_and_gpio(void)
{
	const struct darwin_board *b = darwin_board();

	arbiter = true;
	spmi.core = b->spmi.core;
	spmi.cnfg = b->spmi.cnfg;
	spmi.channels = b->spmi.channels;
	spmi.ee = b->spmi.ee;
	spmi.observer = b->spmi.observer + 0x10000 * spmi.ee;
	pgpio_model.id = b->cameras.pmic_reset;
	spmi_channel(4, &pgpio_model, 3);
	spmi_channel(9, &pgpio_model, spmi.ee);
	pgpio_model.reg[PGPIO_TYPE] = 0x10;
	CHECK(darwin_spmi_map(&camera_spmi), "the arbiter mapped");
}

/* of its two channels the one this system writes through; a write to one of its five registers goes there */
static void
pgpio_through_our_channel(void)
{
	arbiter_and_gpio();
	camera_pgpio_find();
	CHECK(camera_pgpio_found && pgpio_writable && pgpio_channel == 9, "channel 9, ours: %u", pgpio_channel);
	CHECK(logged("channel 4 is the PM8008i's reset GPIO (0x28a00); written by system 3\n") &&
	    logged("channel 9 is the PM8008i's reset GPIO (0x28a00); written by system 0, which is us"), "both said: %s", log_text);
	CHECK(camera_pgpio_put(PGPIO_MODE_CTL, 1, false) && pgpio_model.reg[PGPIO_MODE_CTL] == 1 && spmi.denied == 0,
	    "written, read back");
}

/* its only channel another system's: read through it, never written */
static void
pgpio_only_anothers_channel(void)
{
	uint8_t type = 0;

	arbiter_and_gpio();
	spmi.map[9] = 0;
	camera_pgpio_find();
	CHECK(camera_pgpio_found && !pgpio_writable && pgpio_channel == 4, "channel 4, not ours: %u", pgpio_channel);
	CHECK(camera_pgpio_read(PGPIO_TYPE, &type) == NULL && type == 0x10, "read: %#x", type);
	CHECK(!camera_pgpio_put(PGPIO_MODE_CTL, 1, false) && spmi.writes == 0 && spmi.denied == 0, "not written, not even tried");
	CHECK(camera_broken && logged("a write to the PMIC that may not be made"), "and given up: %s", log_text);
}

/* of all its registers five may be written, and only those */
static void
pgpio_five_registers(void)
{
	unsigned allowed = 0;

	arbiter_and_gpio();
	camera_pgpio_find();
	for (unsigned reg = 0; reg < 256; reg++) {
		bool put;

		camera_broken = false;
		put = camera_pgpio_put((uint8_t)reg, 0, false);
		allowed += put;
		CHECK(put == (reg == 0x40 || reg == 0x41 || reg == 0x42 || reg == 0x44 || reg == 0x46), "register %#x", reg);
	}
	CHECK(allowed == 5 && pgpio_model.writes == 5, "five written: %u", pgpio_model.writes);
}

/* a transfer the arbiter drops is made again, up to three times */
static void
pgpio_dropped(void)
{
	uint8_t type = 0;

	arbiter_and_gpio();
	camera_pgpio_find();
	spmi.drop_reads = 2;
	CHECK(camera_pgpio_read(PGPIO_TYPE, &type) == NULL && type == 0x10, "two reads dropped, the third made");
	spmi.drop_reads = 3;
	CHECK(camera_pgpio_read(PGPIO_TYPE, &type) != NULL, "three dropped: not read");
	spmi.drop_reads = 0;
	spmi.drop_writes = 2;
	CHECK(camera_pgpio_put(PGPIO_EN_CTL, 0x80, false) && pgpio_model.reg[PGPIO_EN_CTL] == 0x80,
	    "two writes dropped, the third made");
	spmi.drop_writes = 3;
	CHECK(!camera_pgpio_put(PGPIO_EN_CTL, 0x00, false) && pgpio_model.reg[PGPIO_EN_CTL] == 0x80 && camera_broken,
	    "three dropped: not written");
}

/* a register that does not take what is written; a channel that is somebody else's by now: given up */
static void
keeps_nothing(struct spmi_peripheral *p __unused, uint8_t reg __unused, uint8_t value __unused) { }

static void
pgpio_given_up(void)
{
	arbiter_and_gpio();
	camera_pgpio_find();
	pgpio_model.written = keeps_nothing;
	CHECK(!camera_pgpio_put(PGPIO_DIG_PULL_CTL, 5, false) && camera_broken, "not taken");
	CHECK(logged("the PM8008i's reset GPIO 0x42 <- 0x05: does not read back (reads 0x00)"), "said: %s", log_text);
	pgpio_model.written = NULL;
	CHECK(!camera_pgpio_put(PGPIO_DIG_PULL_CTL, 5, false) && pgpio_model.reg[PGPIO_DIG_PULL_CTL] == 0,
	    "once given up, nothing more");
	CHECK(camera_pgpio_put(PGPIO_DIG_PULL_CTL, 5, true) && pgpio_model.reg[PGPIO_DIG_PULL_CTL] == 5,
	    "but what puts things back, yes");
	spmi.map[9] = 0x3c000;
	{
		unsigned transfers = spmi.transfers;

		/* (given up on already, the reason is not said again: what is looked at is that nothing was written) */
		CHECK(!camera_pgpio_put(PGPIO_DIG_PULL_CTL, 1, true) && pgpio_model.reg[PGPIO_DIG_PULL_CTL] == 5 &&
		    spmi.transfers == transfers,
		    "a channel that is not its own now: nothing sent through it (%u transfers)", spmi.transfers - transfers);
	}
}

/* how many times `text' is in the log */
static unsigned
said_times(const char *text)
{
	unsigned n = 0;

	for (const char *at = log_text; (at = strstr(at, text)) != NULL; at++) {
		n++;
	}
	return n;
}

/*
 * The PM8008i's registers a write may reach (pm8008_put()): its chip enable, and the set point, mode and enable
 * of the LDOs the sensor is on -- the front camera's 2, 3 and 5 on this board. Anything else is refused before
 * the bus is touched, said, and nothing more written in the run.
 */
static void
pm8008_whitelist(void)
{
	static const struct { uint8_t address; uint16_t reg; const char *what; } refused[] = {
		{ PM8008_CHIP, MISC_CHIP_ENABLE + 1, "the chip's register next to its enable" },
		{ PM8008_REGULATORS, MISC_CHIP_ENABLE, "the enable's number at the regulators' address" },
		{ 0x0a, MISC_CHIP_ENABLE, "another address" },
		{ PM8008_REGULATORS, LDO_BASE(1) + LDO_ENABLE, "an LDO that is not the sensor's (1)" },
		{ PM8008_REGULATORS, LDO_BASE(7) + LDO_ENABLE, "nor 7" },
		{ PM8008_REGULATORS, LDO_BASE(8) + LDO_ENABLE, "past the seventh" },
		{ PM8008_REGULATORS, LDO_BASE(3) + 0x44, "the sensor's LDO, another register of it" },
		{ PM8008_REGULATORS, LDO_BASE(3) + LDO_ENABLE + 1, "nor the one after its enable" },
	};

	board = "phone-video";
	CHECK(camera_sensors_from_board() && camera_sensor_count == 4, "the board's sensors");
	camera_hw = &camera_sensors[2];
	for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		unsigned before = accesses, said = said_times("not to be written");

		camera_broken = false;
		CHECK(!camera_pm8008_put(refused[i].address, refused[i].reg, 0, false) && accesses == before &&
		    said_times("not to be written") == said + 1 && camera_broken, "%s: refused, said, the bus untouched",
		    refused[i].what);
	}
	static const uint16_t allowed[] = { LDO_BASE(2) + LDO_VSET_LB, LDO_BASE(2) + LDO_VSET_UB, LDO_BASE(3) + LDO_MODE_CTL1,
		LDO_BASE(5) + LDO_ENABLE };
	for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
		unsigned said = said_times("not to be written");

		camera_broken = false;
		(void)camera_pm8008_put(PM8008_REGULATORS, allowed[i], 0, false);
		CHECK(said_times("not to be written") == said, "register %#x of the sensor's LDOs: not refused", allowed[i]);
	}
	camera_broken = false;
	(void)camera_pm8008_put(PM8008_CHIP, MISC_CHIP_ENABLE, 0, false);
	CHECK(said_times("not to be written") == sizeof(refused) / sizeof(refused[0]), "the chip's enable: not refused");
	camera_broken = true;
	CHECK(!camera_pm8008_put(PM8008_CHIP, MISC_CHIP_ENABLE, 0, false), "after a fault: not even the enable");
	/* (what switches the rails off after a fault writes all the same) */
	{
		unsigned before = accesses;

		(void)camera_pm8008_put(PM8008_CHIP, MISC_CHIP_ENABLE, 0, true);
		CHECK(accesses > before, "forced: tried on the bus after a fault: %u accesses", accesses - before);
	}
	/* the first LDO and the seventh, when they are the sensor's (the wide one's vdig, the macro's vana) */
	camera_hw = &camera_sensors[1];
	camera_broken = false;
	(void)camera_pm8008_put(PM8008_REGULATORS, LDO_BASE(1) + LDO_ENABLE, 0, false);
	camera_hw = &camera_sensors[0];
	camera_broken = false;
	(void)camera_pm8008_put(PM8008_REGULATORS, LDO_BASE(7) + LDO_ENABLE, 0, false);
	CHECK(said_times("not to be written") == sizeof(refused) / sizeof(refused[0]),
	    "LDO1 and LDO7 when they are the sensor's: not refused");
}

/*
 * camcc's registers a write may reach (camcc_put()): the titan top power domain, the sensor's MCLK root and branch, and
 * PLL2 from its first register to its status; each is read back, and one that does not read back is a fault
 */
static void
camcc_whitelist(void)
{
	CHECK(camera_sensors_from_board(), "the board's sensors");
	camera_select_sensor(1);
	camera_camcc = CAMCC_AT;
	const uint32_t allowed[] = { TITAN_TOP_GDSCR, MCLK_CMD_RCGR, MCLK_CFG_RCGR, MCLK_M, MCLK_N, MCLK_D, MCLK_CBCR, PLL2_BASE,
		PLL2_BASE + PLL2_STATUS };
	const uint32_t refused[] = { PLL2_BASE - 4, PLL2_BASE + PLL2_STATUS + 4, MCLK_D + 4, MCLK_CBCR + 4, TITAN_TOP_GDSCR + 4, 0 };

	for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
		camera_broken = false;
		CHECK(camcc_put(allowed[i], 0x5a5a0000u + i, ~0u) && camcc_memory[allowed[i] / 4] == 0x5a5a0000u + i && !camera_broken,
		    "%#x: written and read back", allowed[i]);
	}
	for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
		unsigned before = camcc_writes;

		camera_broken = false;
		CHECK(!camcc_put(refused[i], 0x77, ~0u) && camcc_writes == before && camera_broken &&
		    camcc_memory[refused[i] / 4] != 0x77,
		    "%#x: refused, nothing written", refused[i]);
	}
	CHECK(said_times("a camcc register that is not to be written") == sizeof(refused) / sizeof(refused[0]), "each said");
	/* one that does not keep what is written: a fault; one whose other bits differ, where only some are looked at: not */
	camera_broken = false;
	camcc_deaf = MCLK_M;
	CHECK(!camcc_put(MCLK_M, 0x1234, ~0u) && camera_broken && logged("but it reads 0x5a5a0003"), "not as written: %s", log_text);
	camera_broken = false;
	CHECK(camcc_put(MCLK_M, 0x5a5a0001, 1) && !camera_broken, "the bit looked at is as written");
	camcc_deaf = -1;
	/* a bit waited for: found at once, or not in the time given */
	camcc_memory[MCLK_CBCR / 4] = 0x80000001u;
	CHECK(wait_bits(MCLK_CBCR, 1, 1, 100) && !wait_bits(MCLK_CBCR, 1u << 31, 0, 30), "waited for");
}

/* the titan top power domain: left as it is when on and not collapsed, switched on when it is asked to collapse */
static void
titan_top_power_domain(void)
{
	CHECK(camera_sensors_from_board(), "the board's sensors");
	camera_select_sensor(1);
	camera_camcc = CAMCC_AT;
	camcc_memory[TITAN_TOP_GDSCR / 4] = GDSC_ON;
	CHECK(camera_gdsc_on() && logged("the titan top power domain was on already") && camcc_writes == 0 && !camera_gdsc_switched,
	    "left: %s", log_text);
	camcc_memory[TITAN_TOP_GDSCR / 4] = GDSC_ON | GDSC_COLLAPSE;
	CHECK(camera_gdsc_on() && camcc_writes == 1 && camera_gdsc_switched && camcc_memory[TITAN_TOP_GDSCR / 4] == GDSC_ON,
	    "on but asked to collapse: the collapse taken away (%#x)", camcc_memory[TITAN_TOP_GDSCR / 4]);
}

/*
 * MCLK at 24 MHz from PLL2, and off again: the RCG as found -- a configuration with an M/N counter of its own, as
 * Android leaves it -- with its M, N and D, all four taken by the update that puts it back. M, N and D went back
 * after that update, and the RCG ran on with PLL2's M/N under the configuration it was found with.
 */
static void
mclk_put_back(void)
{
	static const uint32_t found[4] = { 0x2613u, 0xab01u, 0xffb5u, 0xffb4u };   /* cfg (dual edge, source 6, /10), m, n, d */

	CHECK(camera_sensors_from_board(), "the board's sensors");
	camera_select_sensor(1);
	camera_camcc = CAMCC_AT;
	mclk_cmd_at = MCLK_CMD_RCGR;
	mclk_cbcr_at = MCLK_CBCR;
	pll2_mode_at = PLL2_BASE + PLL2_MODE;
	for (unsigned r = 0; r < 4; r++) {
		camcc_memory[MCLK_CFG_RCGR / 4 + r] = found[r];
	}
	CHECK(camera_mclk_on(24000) && !camera_broken, "on at 24 MHz: %s", log_text);
	CHECK(mclk_taken[0] != found[0] && (mclk_taken[1] & 0xff) == 1, "PLL2's configuration taken: cfg %#x m %#x", mclk_taken[0],
	    mclk_taken[1]);
	camera_mclk_off();
	for (unsigned r = 0; r < 4; r++) {
		CHECK(camcc_memory[MCLK_CFG_RCGR / 4 + r] == found[r], "register %u as found: %#x", r,
		    camcc_memory[MCLK_CFG_RCGR / 4 + r]);
		CHECK(mclk_taken[r] == found[r], "register %u taken by the last update as found: %#x, not %#x", r, mclk_taken[r],
		    found[r]);
	}
	mclk_cmd_at = mclk_cbcr_at = pll2_mode_at = -1;
}

/*
 * An RCG of the camera's clocks whose configuration does not read back as written: a fault, said; and at
 * clocks_down() the RCG is put back as found. It was written but not marked as set, and stayed as written.
 */
static void
titan_rcg_put_back(void)
{
	const uint32_t found = 0x00100004u;
	uint32_t cfg;

	CHECK(camera_sensors_from_board(), "the board's sensors");
	camera_select_sensor(1);
	camera_camcc = CAMCC_AT;
	cfg = CAMERA.slow_ahb_rcg + 4;
	camcc_garbled = cfg;
	camcc_memory[cfg / 4] = found;
	CHECK(!camera_clocks_up() && camera_broken && logged("did not read back"), "refused: %s", log_text);
	CHECK(camcc_memory[cfg / 4] != found, "written");
	camera_clocks_down();
	CHECK(camcc_memory[cfg / 4] == found, "put back as found: %#x", camcc_memory[cfg / 4]);
}

/* a sensor's table (RWCTAB02): its head, `modes' modes, two power sequences of `power' entries, and `tables' */
static uint8_t table[4096];

static uint64_t
make_table(uint32_t modes, uint32_t power, uint32_t tables)
{
	struct camera_tab_head head = { .slave = 0x20, .address_bytes = 2, .data_bytes = 1, .id_address = 0x300b, .id = 0x16, .id_mask = 0xff,
		                  .modes = modes };
	uint8_t *at = table + sizeof(head) + modes * sizeof(struct camera_tab_mode);

	memset(table, 0, sizeof(table));
	memcpy(head.magic, "RWCTAB02", 8);
	memcpy(table, &head, sizeof(head));
	for (int p = 0; p < 2; p++) {
		memcpy(at, p ? "power-of" : "power-on", 8);
		memcpy(at + 8, &power, 4);
		at += 12 + power * sizeof(struct camera_tab_entry);
	}
	memcpy(at, &tables, 4);
	return (uint64_t)(at + 4 - table);
}

/* whether ctab_load() takes the table as made, `size' bytes of it */
static bool
takes(uint64_t size)
{
	table_file = table;
	table_size = size;
	return camera_tab_load();
}

/*
 * A sensor's table taken only when it is one: its magic, 1 to 16 modes, and the two power sequences and the
 * count of tables all within the file -- a file cut anywhere short of its end is refused, not read past
 */
static void
camera_table(void)
{
	uint64_t whole;

	board = "phone-video";
	CHECK(camera_sensors_from_board(), "the board's sensors");
	camera_hw = &camera_sensors[2];
	whole = make_table(2, 3, 0);
	CHECK(takes(whole), "a table as it should be: %s", log_text);
	CHECK(camera_tab->modes == 2 && ctab_power == table + sizeof(struct camera_tab_head) + 2 * sizeof(struct camera_tab_mode) &&
	    ctab_tables == table + whole - 4, "its parts where they are");
	CHECK(!takes(whole - 1) && !takes(whole - 4 - 12) && !takes(sizeof(struct camera_tab_head) - 1) && !takes(0), "cut short: refused");
	CHECK(!takes(whole - 4 - 12 - 3 * sizeof(struct camera_tab_entry) - 1), "cut in the second power sequence: refused");
	CHECK(takes(make_table(16, 0, 0)), "16 modes");
	CHECK(!takes(make_table(17, 0, 0)) && !takes(make_table(0, 0, 0)), "17 modes, or none: refused");
	whole = make_table(1, 0, 0);
	table[7] = '3';
	CHECK(!takes(whole), "another magic: refused");
	whole = make_table(1, 0, 0);
	memcpy(table + sizeof(struct camera_tab_head) + sizeof(struct camera_tab_mode) + 8, &(uint32_t){ 0x40000000 }, 4);
	CHECK(!takes(whole), "a power sequence that says it is longer than the file: refused");
}

/*
 * An LDO the PM8008i has not (a board's eighth or ninth): refused before the bus is touched or anything is
 * remembered of it, and switching it off is nothing
 */
static void
ldo_past_seventh(void)
{
	struct darwin_board *board = board_to_change();
	unsigned before;

	board->cameras.sensors[2].vana = (struct darwin_camera_supply){ DARWIN_SUPPLY_LDO, 8, 2800, 0, 0 };
	board->cameras.sensors[2].vdig = (struct darwin_camera_supply){ DARWIN_SUPPLY_LDO, 9, 1200, 0, 0 };
	CHECK(camera_sensors_from_board(), "the board's sensors");
	camera_select_sensor(2);
	before = accesses;
	CHECK(!camera_ldo_on(8, 2800) && camera_broken && accesses == before, "LDO8: refused, the bus untouched (%u accesses)",
	    accesses - before);
	CHECK(logged("PM8008i LDO8: the chip has LDO1 to LDO7"), "said: %s", log_text);
	camera_broken = false;
	CHECK(!camera_ldo_on(9, 1200) && camera_broken && accesses == before, "LDO9: refused");
	camera_broken = false;
	CHECK(!camera_ldo_on(0, 2800) && camera_broken && accesses == before, "LDO0: refused");
	camera_ldo_off(8);
	camera_ldo_off(9);
	camera_ldo_off(0);
	CHECK(accesses == before, "switched off: nothing (%u accesses)", accesses - before);
}

/* a sensor on a CSIPHY past the fourth (camera { } may list eight): mapped where it is, as the others */
static void
csiphy_past_fourth(void)
{
	struct darwin_board *board = board_to_change();

	board->camera.csiphy_count = DARWIN_CAMERA_CLOCKS;
	board->cameras.sensors[1].csiphy = DARWIN_CAMERA_CLOCKS - 1;
	CHECK(camera_sensors_from_board() && camera_sensors[1].csiphy == DARWIN_CAMERA_CLOCKS - 1, "taken: %s", log_text);
	camera_select_sensor(1);
	camera_camcc = CAMCC_AT;
	camcc_memory[TITAN_TOP_GDSCR / 4] = GDSC_ON;
	/* (RPMh's database has no rails here: titan_up() stops at them, after the CSIPHY is mapped) */
	board->rpmh.cmd_db_size = SIZE;
	empty();
	CHECK(!camera_titan_up(), "stopped at the rails");
	CHECK(camera_csiphy == CSIPHY_PHYS(DARWIN_CAMERA_CLOCKS - 1), "CSIPHY %u at %#lx: %#lx", DARWIN_CAMERA_CLOCKS - 1,
	    (unsigned long)CSIPHY_PHYS(DARWIN_CAMERA_CLOCKS - 1), (unsigned long)camera_csiphy);
	camera_select_sensor(2);
	camera_broken = false;
	(void)camera_titan_up();
	CHECK(camera_csiphy == CSIPHY_PHYS(0), "the front one's, CSIPHY 0, after it");
}

/* RPMh's database with the rails and the lens motor's supply, and the sequencer where the camera finds it */
#define CX_AT           0x30000u
#define MX_AT           0x30010u
#define VAF_AT          0x40800u

static void
rpmh_there(void)
{
	static const uint16_t levels[] = { 0, 16, 48, 64, 128, 192, 256, 384 };
	static const struct resource rails[] = { { "cx.lvl", CX_AT, levels, sizeof(levels) },
	    { "mx.lvl", MX_AT, levels, sizeof(levels) } };
	static const struct resource regulators[] = { { "ldoc9", VAF_AT, NULL, 0 } };
	struct darwin_board *board = board_to_change();

	empty();
	slave(0, CMD_DB_ARC, rails, 2);
	slave(1, CMD_DB_VRM, regulators, 1);
	board->rpmh.cmd_db_size = SIZE;
	rsc_tcs_at = board->rpmh.tcs_offset;
	CHECK(camera_sensors_from_board(), "the board's sensors");
	camera_select_sensor(1);               /* (the wide one: its lens motor's supply is ldoc9 at 2800 mV) */
	camera_camcc = CAMCC_AT;
}

/* whether the last request sent `address' <- `value' */
static bool
last_sent(unsigned from, uint32_t address, uint32_t value)
{
	for (unsigned i = from; i < rpmh_sends; i++) {
		if (rpmh_sent[i].address == address && rpmh_sent[i].value == value) {
			return true;
		}
	}
	return false;
}

/*
 * The lens motor's supply: a vote RPMh did not answer may be in force, and is given back as one it answered --
 * its enable -- and asked again until RPMh says it took the withdrawal; one never sent (the TCS
 * busy) is not given back
 */
static void
vaf_given_back(void)
{
	unsigned from;

	rpmh_there();
	rpmh_deaf = true;
	CHECK(!vaf(true) && rpmh_triggers == 1, "sent, not answered");
	CHECK(last_sent(0, VAF_AT, 2800) && last_sent(0, VAF_AT + 8, 7) && last_sent(0, VAF_AT + 4, 1),
	    "2800 mV, high power, on");
	from = rpmh_sends;
	camera_af_down();
	CHECK(rpmh_triggers == 2, "given back at the end all the same: %u requests", rpmh_triggers);
	CHECK(last_sent(from, VAF_AT + 4, 0) && rpmh_sends == from + 1, "off: its enable alone");
	/* the withdrawal not answered either: asked again at the next end (the run's: darwin_camera_quiesce()) */
	rpmh_deaf = false;
	from = rpmh_sends;
	camera_af_down();
	CHECK(rpmh_triggers == 3 && last_sent(from, VAF_AT + 4, 0), "asked again: %u requests", rpmh_triggers);
	camera_af_down();
	CHECK(rpmh_triggers == 3, "taken: not again");
	/* the TCS busy: nothing sent, nothing to give back */
	rpmh_busy = true;
	CHECK(!vaf(true) && rpmh_triggers == 3, "busy: not sent");
	rpmh_busy = false;
	camera_af_down();
	CHECK(rpmh_triggers == 3, "nothing given back that was not sent: %u requests", rpmh_triggers);
	/* answered at once: given back once */
	CHECK(vaf(true) && rpmh_triggers == 4, "taken");
	camera_af_down();
	camera_af_down();
	CHECK(rpmh_triggers == 5, "given back once: %u requests", rpmh_triggers);
}

/* the rails, the same: a withdrawal RPMh did not answer is made again, at the latest at the run's end */
static void
rails_given_back(void)
{
	unsigned from;

	rpmh_there();
	rpmh_deaf = true;
	CHECK(!camera_rails(true) && camera_rails_voted, "sent, not answered: voted all the same");
	from = rpmh_sends;
	camera_titan_down();
	CHECK(rpmh_triggers == 2 && last_sent(from, CX_AT, 0) && last_sent(from, MX_AT, 0), "given back: %u requests", rpmh_triggers);
	CHECK(camera_rails_voted, "not answered: still to be given back");
	rpmh_deaf = false;
	camera_level = 5;
	camera_tlmm = 0x1000;                  /* (what quiesce looks at to know the camera was started) */
	from = rpmh_sends;
	darwin_camera_quiesce();
	CHECK(rpmh_triggers == 3 && last_sent(from, CX_AT, 0) && last_sent(from, MX_AT, 0) && !camera_rails_voted,
	    "at the run's end, asked again and taken: %u requests", rpmh_triggers);
	camera_titan_down();
	CHECK(rpmh_triggers == 3, "not again");
	rpmh_busy = true;
	camera_leaving = false;
	CHECK(!camera_rails(true) && !camera_rails_voted, "the TCS busy: nothing sent, nothing voted");
}

/* a table with these modes (width, height, frames a second): one D-PHY lane each, RAW10 */
static void
modes_table(const uint32_t (*modes)[3], uint32_t count)
{
	uint64_t whole = make_table(count, 0, 0);

	for (uint32_t m = 0; m < count; m++) {
		struct camera_tab_mode mode = { .width = modes[m][0], .height = modes[m][1], .lanes = 1, .pixel_clock = 100000000,
			                  .line_length = 2000, .frame_length = 1300, .fps_milli = modes[m][2] * 1000,
			                  .data_type = RAW10_DT };

		memcpy(table + sizeof(struct camera_tab_head) + m * sizeof(struct camera_tab_mode), &mode, sizeof(mode));
	}
	table_file = table;
	table_size = whole;
}

/*
 * A mode asked for by number (DARWIN_CAMERA_SENSOR's b, cam_mode) within what the sessions take, as the usual
 * one is chosen: past 13 megapixels or 30 frames a second it is refused, said, and nothing changes
 */
static void
mode_past_limits(void)
{
	static const uint32_t modes[][3] = { { 1600, 1200, 30 }, { 12000, 9000, 30 }, { 1920, 1080, 120 }, { 4000, 3000, 30 } };

	CHECK(camera_sensors_from_board(), "the board's sensors");
	modes_table(modes, 4);
	CHECK(darwin_select(2, ~0u) && darwin_mode_n == 3, "the usual one: the 12-megapixel 4:3 one (%u)", darwin_mode_n);
	CHECK(!darwin_select(2, 1) && darwin_mode_n == 3, "108 megapixels asked for: refused");
	CHECK(logged("mode 1 (12000x9000, 30.000 frames/s) is more than the sessions take"), "said: %s", log_text);
	CHECK(!darwin_select(2, 2) && darwin_mode_n == 3, "120 frames a second asked for: refused");
	CHECK(darwin_select(2, 0) && darwin_mode_n == 0 && darwin_mode->width == 1600, "one within: taken");
	CHECK(!camera_broken, "nothing given up");
}

/*
 * The three places of the frames for Darwin. Two readers hold two of them, so no address could be given at the
 * last SOF: the IFE writes the next frame where it wrote this one, and the frame is not given to a reader (who would
 * copy it as it is written over); a place a reader holds stays its, whatever the IFE does.
 */
static void
read_place_kept(void)
{
	int writing = 0, next = -1;

	CHECK(camera_sensors_from_board(), "the board's sensors");
	place[0].state = PLACE_WRITING;
	place[1].state = PLACE_READING;
	place[2].state = PLACE_READING;
	place[1].sequence = 1;
	place[2].sequence = 2;
	darwin_frames_done = 3;
	CHECK(!place_written(writing, next) && place[0].state == PLACE_WRITING, "frame 3 done, no other place given: dropped");
	place_started(&writing, &next);
	CHECK(writing == 0 && next == -1 && darwin_writes_late == 1 && place[1].state == PLACE_READING &&
	    place[2].state == PLACE_READING,
	    "frame 4 where frame 3 went; the readers' places theirs");
	/* a reader done: its place for the frame after the next */
	place[1].state = PLACE_READY;
	darwin_frames_done = 4;
	CHECK(!place_written(writing, next) && place[0].state == PLACE_WRITING, "frame 4: dropped too (frame 5 goes there)");
	place_started(&writing, &next);
	CHECK(writing == 0 && next == 1 && place[1].state == PLACE_QUEUED, "frame 6's place given: 1");
	darwin_frames_done = 5;
	CHECK(place_written(writing, next) && place[0].state == PLACE_READY && place[0].sequence == 5, "frame 5: a reader's to take");
	place_started(&writing, &next);
	CHECK(writing == 1 && place[1].state == PLACE_WRITING && next == 0 && place[2].state == PLACE_READING, "frame 6 into place 1");
	/* a place a reader took, where the IFE writes all the same (no address given): it stays the reader's */
	place[0].state = PLACE_READING;
	place[1].state = PLACE_READING;
	place[2].state = PLACE_READING;
	writing = 1;
	next = -1;
	place_started(&writing, &next);
	CHECK(writing == 1 && place[1].state == PLACE_READING && next == -1, "a reader's place is not taken back");
	CHECK(!place_written(writing, next) && place[1].state == PLACE_READING, "nor made ready under it");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "as_before", as_before }, { "pgpio_through_our_channel", pgpio_through_our_channel },
		{ "pgpio_only_anothers_channel", pgpio_only_anothers_channel }, { "pgpio_five_registers", pgpio_five_registers },
		{ "pgpio_dropped", pgpio_dropped }, { "pgpio_given_up", pgpio_given_up }, { "unknown_chip", unknown_chip },
		    { "no_such_clock", no_such_clock }, { "no_sensor", no_sensor },
		{ "clock_plan", clock_plan }, { "pm8008_whitelist", pm8008_whitelist },
		{ "camcc_whitelist", camcc_whitelist }, { "titan_top_power_domain", titan_top_power_domain },
		{ "mclk_put_back", mclk_put_back }, { "titan_rcg_put_back", titan_rcg_put_back },
		{ "camera_table", camera_table }, { "ldo_past_seventh", ldo_past_seventh },
		    { "csiphy_past_fourth", csiphy_past_fourth },
		{ "vaf_given_back", vaf_given_back }, { "rails_given_back", rails_given_back },
		    { "mode_past_limits", mode_past_limits },
		{ "read_place_kept", read_place_kept },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	board = "phone-video";
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
