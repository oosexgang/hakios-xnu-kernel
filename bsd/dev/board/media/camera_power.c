/*
 * The camera powered and spoken to: its sensors as the board wires them, their pins, I2C by hand on the PM8008i regulator's bus and on
 * the sensors' own, and that PMIC -- let out of reset through a GPIO of the phone's main PMIC, asked who it is, its LDOs switched.
 */
#include "camera.h"

/*
 * The sensors come from the board (camera { } and its sensor@N { } in board.dts): where each is wired
 * -- its CCI master's pins (taken by hand), the reset, which MCLK (its pin, function 1, cam_mclk, at 4 mA),
 * the CSIPHY, and how the module file's power sequence switches its supplies (a PM8008 LDO at the device
 * tree's voltage, or a GPIO that switches a fixed regulator). What a sensor is -- its module file, how its
 * exposure registers are laid out, its colour order and gains -- is its chip's, in chips[] below. Boot-arg
 * cam_sensor=NAME picks one by its name in the board (the start of it, up to a dash, will do: "ultra");
 * without it, the board's test-sensor, and for cam=5 its darwin-sensor (the back camera; darwin-front, the front one).
 */

/* ---- the sensors, and their pins ------------------------------------------------------------------------ */

vm_offset_t camera_tlmm;

/* the sensor chips this driver knows (tools/boards.py's CAMERA_CHIPS is this list's names) */
static const struct chip {
	const char *    name;           /* as the board names it, and for the frames' header */
	const char *    tab;            /* its module file, in fw/ of the small image (userland/components/camera/tools/camsensor.py) */
	uint8_t         regs;           /* the exposure registers: CAMERA_REGS_... */
	uint8_t         bayer;          /* the picture's order as it comes here (camraw.py's codes: 1 GRBG, 3 BGGR) */
	uint8_t         pattern_bayer;  /* ... and its own colour bars' (its module file's "tpgon") */
	bool            exposure;       /* cam_shutter, cam_gain and cam_vblank have been tried on it */
	uint16_t        gain_unity, gain_max;   /* the analog gain register's 1x, and the most it is given */
} chips[] = {
	{ "OV02B10", "camera-ov02b10.tab", CAMERA_REGS_OV_PAGED, 3, 2, true, 16, 0xf8 },
	{ "S5KHM2SD", "camera-s5khm2sd.tab", CAMERA_REGS_SMIA, 1, 2, true, 32, 0x800 },
	{ "OV16A1Q", "camera-ov16a1q.tab", CAMERA_REGS_OV16, 3, 0, false, 0x100, 0xf80 },
	{ "S5K4H7", "camera-s5k4h7.tab", CAMERA_REGS_SMIA, 1, 2, false, 32, 0x200 },
};
struct camera_sensor_hw camera_sensors[4];
unsigned camera_sensor_count;
const struct camera_sensor_hw *camera_hw = &camera_sensors[0];

/* The board's sensors, each with its chip's ways; false (and said why) when one of them cannot be worked with. */
bool
camera_sensors_from_board(void)
{
	const struct darwin_board *board = darwin_board();

	for (unsigned i = 0; i < board->cameras.sensor_count && i < sizeof(camera_sensors) / sizeof(camera_sensors[0]); i++) {
		const struct darwin_camera_sensor *wired = &board->cameras.sensors[i];
		const struct chip *chip = NULL;
		struct camera_sensor_hw *to = &camera_sensors[i];

		for (unsigned c = 0; c < sizeof(chips) / sizeof(chips[0]); c++) {
			chip = strcmp(chips[c].name, wired->chip) == 0 ? &chips[c] : chip;
		}
		if (chip == NULL || wired->mclk >= board->camera.mclk_count || wired->csiphy >= board->camera.csiphy_count) {
			say("camera: disabled: the board's %s camera is %s, which this driver does not know\n", wired->name,
			    chip == NULL ? wired->chip : "on an MCLK or a CSIPHY the SoC has not");
			return false;
		}
		snprintf(to->name, sizeof(to->name), "%s (%s)", wired->name, chip->name);
		snprintf(to->bus_name, sizeof(to->bus_name), "CCI %u master %u", wired->cci, wired->cci_master);
		to->tab = chip->tab;
		to->chip = chip->name;
		to->regs = chip->regs;
		to->bayer = chip->bayer;
		to->pattern_bayer = chip->pattern_bayer;
		to->exposure = chip->exposure;
		to->gain_unity = chip->gain_unity;
		to->gain_max = chip->gain_max;
		to->sda = wired->sda;
		to->scl = wired->scl;
		to->reset = wired->reset;
		to->mclk_pin = wired->mclk_pin;
		to->mclk_cmd = board->camera.mclk_rcg[wired->mclk];
		to->mclk_cbcr = board->camera.mclk_branch[wired->mclk];
		to->csiphy = wired->csiphy;
		to->phy_cbcr = board->camera.csiphy_branch[wired->csiphy];
		to->timer_cmd = board->camera.csiphy_timer_rcg[wired->csiphy];
		to->timer_cbcr = board->camera.csiphy_timer_branch[wired->csiphy];
		to->vana = wired->vana;
		to->vdig = wired->vdig;
		to->vio = wired->vio;
		to->focus_motor = wired->focus_motor != 0;
		camera_sensor_count = i + 1;
	}
	if (camera_sensor_count == 0) {
		say("camera: disabled: the board's camera { } names no sensor\n");
		return false;
	}
	return true;
}
unsigned camera_hw_index;

void
camera_show_pin(unsigned pin, const char *what)
{
	char text[72];

	say("camera: gpio%u (%s): %s\n", pin, what, gpio_text(pin, text));
}

/* The pins written while powered up, as they were found, to be put back: the reset pin, MCLK's, a supply's (supply_on()). */
uint32_t camera_found_reset_cfg, camera_found_reset_io, camera_found_mclk_cfg;
bool camera_pins_found;

/* the sensor's reset and MCLK pins as they are now (to be put back when it is powered down) */
void
camera_find_pins(void)
{
	camera_found_reset_cfg = rd(GPIO_CFG(camera_hw->reset));
	camera_found_reset_io = rd(GPIO_IO(camera_hw->reset));
	camera_found_mclk_cfg = rd(GPIO_CFG(camera_hw->mclk_pin));
	camera_pins_found = true;
}

void
camera_reset_pin(bool high)
{
	wr(GPIO_IO(camera_hw->reset), high ? 2 : 0);
	wr(GPIO_CFG(camera_hw->reset), CFG_OUTPUT | CFG_DRIVE_MA(2));         /* GPIO, no pull, 2 mA: Android's cam_sensor_active_* */
}

/* ---- I2C by hand (as in bsd/dev/board/input/haptic.c) ---------------------------------------------------------- */

struct camera_bus camera_pmic_bus = { .name = "the PM8008i's I2C" };    /* (its pins: the board's camera { } pmic_pins) */
struct camera_bus camera_cci_bus;              /* the sensor's (from hw) */

static void
i2c_start(struct camera_bus *b)
{
	i2c_gpio_start(&b->pins);
}

static void
i2c_stop(struct camera_bus *b)
{
	i2c_gpio_stop(&b->pins);
}

static bool
i2c_write(struct camera_bus *b, uint8_t byte)
{
	return i2c_gpio_write(&b->pins, byte);
}

static uint8_t
i2c_read(struct camera_bus *b, bool more)
{
	return i2c_gpio_read(&b->pins, more);
}

static void
bus_give_back(struct camera_bus *b)
{
	i2c_gpio_give_back(&b->pins);
}

/*
 * The bus taken for a transaction. A sensor stopped in the middle of a byte -- the camera switched
 * away from it between frames, its digital rail left on because the driver found it on -- goes on
 * holding the data line down: it is clocked out of that byte (bsd/dev/board/soc/i2c_gpio.h). This is what kept
 * the wide camera's bus (CCI 0 master 1) for the rest of a session once Camera.app had switched to
 * the front camera and back.
 */
static bool
bus_take(struct camera_bus *b)
{
	unsigned clocks = 0;

	if (i2c_gpio_take(&b->pins)) {
		return true;
	}
	if (i2c_gpio_unwedge(&b->pins, &clocks)) {
		say("camera: %s: the data line was held down and came back after %u clock(s)\n", b->name, clocks);
		return true;
	}
	say("camera: %s is not at rest (gpio%u reads %u, gpio%u reads %u): not touched\n", b->name, b->pins.sda,
	    i2c_gpio_level(b->pins.sda), b->pins.scl, i2c_gpio_level(b->pins.scl));
	return false;
}

/*
 * A transaction: `out' (the register's address, and for a write the data) written, then for a read
 * `in_count' bytes read after a repeated start. False if anybody did not acknowledge.
 */
bool
camera_i2c(struct camera_bus *b, uint8_t address, const uint8_t *out, unsigned out_count, uint8_t *in, unsigned in_count)
{
	bool answered;

	if (!bus_take(b)) {
		return false;
	}
	i2c_start(b);
	answered = i2c_write(b, (uint8_t)(address << 1));
	for (unsigned i = 0; answered && i < out_count; i++) {
		answered = i2c_write(b, out[i]);
	}
	if (answered && in_count != 0) {
		i2c_start(b);
		answered = i2c_write(b, (uint8_t)(address << 1 | 1));
		for (unsigned i = 0; answered && i < in_count; i++) {
			in[i] = i2c_read(b, i + 1 < in_count);
		}
	}
	i2c_stop(b);
	bus_give_back(b);
	return answered;
}

/* ---- the PMIC's GPIO of the PM8008i's reset, through the arbiter (bsd/dev/board/soc/spmi.h: as in bsd/dev/board/video/torch.c) ---- */

struct darwin_spmi camera_spmi;
static vm_offset_t pgpio_write;
static uint16_t pgpio_channel;
bool camera_pgpio_found;
static bool pgpio_writable;

static void
arbiter_lock(void)
{
	if (!camera_leaving) {
		darwin_spmi_lock();
	}
}

static void
arbiter_unlock(void)
{
	if (!camera_leaving) {
		darwin_spmi_unlock();
	}
}

const char *
camera_pgpio_read(uint8_t reg, uint8_t *value)
{
	const char *problem = "no channel";

	for (int tries = 0; camera_pgpio_found && tries < 3; tries++) {
		arbiter_lock();
		problem = darwin_spmi_read(darwin_spmi_observer(&camera_spmi, pgpio_channel), reg, value, 1);
		arbiter_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

/* One of GPIO 3's five registers above written and read back (when `force', also after something went wrong). */
bool
camera_pgpio_put(uint8_t reg, uint8_t value, bool force)
{
	const char *problem = NULL;
	uint8_t back = 0xff;

	if ((camera_broken && !force) || !pgpio_writable || pgpio_write == 0 || (reg != PGPIO_MODE_CTL && reg != PGPIO_DIG_VIN_CTL &&
	    reg != PGPIO_DIG_PULL_CTL && reg != PGPIO_OUT_SOURCE_CTL && reg != PGPIO_EN_CTL)) {
		camera_give_up("a write to the PMIC that may not be made");
		return false;
	}
	if (SPMI_ID_OF(darwin_spmi_channel_map(&camera_spmi, pgpio_channel)) != PGPIO_ID) {
		camera_give_up("the arbiter's channel is no longer the PM8008i's reset GPIO");
		return false;
	}
	for (int tries = 0; tries < 3; tries++) {
		arbiter_lock();
		problem = darwin_spmi_write(pgpio_write, reg, value);
		arbiter_unlock();
		if (problem == NULL || strcmp(problem, SPMI_SAYS_DROPPED) != 0) {
			break;
		}
	}
	if (problem != NULL || (problem = camera_pgpio_read(reg, &back)) != NULL || back != value) {
		say("camera: the PM8008i's reset GPIO 0x%02x <- 0x%02x: %s (reads 0x%02x)\n", reg, value,
		    problem ? problem : "does not read back", back);
		camera_give_up("a write to the PMIC that failed");
		return false;
	}
	return true;
}

void
camera_pgpio_find(void)
{
	for (uint32_t n = 0; n < camera_spmi.channels; n++) {
		uint32_t map = darwin_spmi_channel_map(&camera_spmi, n), owner;

		if (map == 0 || SPMI_ID_OF(map) != PGPIO_ID) {
			continue;
		}
		owner = darwin_spmi_channel_owner(&camera_spmi, n);
		say("camera: channel %u is the PM8008i's reset GPIO (%#x); written by system %u%s\n", n, map, owner,
		    owner == camera_spmi.system ? ", which is us" : "");
		if (!camera_pgpio_found || owner == camera_spmi.system) {
			camera_pgpio_found = true;
			pgpio_channel = (uint16_t)n;
			pgpio_writable = owner == camera_spmi.system;
		}
	}
	if (camera_pgpio_found && pgpio_writable) {
		pgpio_write = darwin_spmi_map_write(&camera_spmi, pgpio_channel);
	}
}

/* GPIO 3 as Android's "pm8008i_active" has it: enabled, an output of the normal function, high, VIN0, no pull. */
uint8_t camera_pgpio_found_regs[5];             /* DIG_VIN_CTL, DIG_PULL_CTL, MODE_CTL, OUT_SOURCE_CTL, EN_CTL as found */
bool camera_pgpio_changed;

bool
camera_pgpio_active(uint8_t *regs)
{
	return (regs[0] & 7) == 0 && (regs[1] & 7) == 5 && (regs[2] & 3) == 1 && regs[3] == 0x80 && (regs[4] & 0x80);
}

const uint8_t camera_pgpio_which[5] = { PGPIO_DIG_VIN_CTL, PGPIO_DIG_PULL_CTL, PGPIO_MODE_CTL, PGPIO_OUT_SOURCE_CTL, PGPIO_EN_CTL };

bool
camera_pgpio_read_all(uint8_t *regs)
{
	for (int i = 0; i < 5; i++) {
		if (camera_pgpio_read(camera_pgpio_which[i], &regs[i]) != NULL) {
			return false;
		}
	}
	return true;
}

/* ---- the PM8008i ----------------------------------------------------------------------------------- */

/* LDO n is one of the sensor's supplies, at that set point. */
static bool
sensor_ldo(unsigned n, unsigned mv)
{
	const struct darwin_camera_supply *all[3] = { &camera_hw->vana, &camera_hw->vdig, &camera_hw->vio };

	for (int i = 0; i < 3; i++) {
		if (all[i]->kind == DARWIN_SUPPLY_LDO && all[i]->ldo == n && (mv == 0 || all[i]->mv == mv)) {
			return true;
		}
	}
	return false;
}

/*
 * The PM8008i's I2C is bit-banged, on a bus whose lines the phone's own firmware holds as well, and
 * a transfer now and then goes unanswered -- more often the longer the run, and most often right
 * after the camera has been switched off and on again. Taken for a fault the first time, the camera
 * was gone for the rest of the run (give_up: nothing more is written); asked again, the chip
 * answers. The number of goes that were needed is said at the end of the run.
 */
#define PM8008_GOES             4

uint64_t camera_pm8008_retries;

bool
camera_pm8008_get(uint8_t address, uint16_t reg, uint8_t *values, unsigned count)
{
	uint8_t where[2] = { (uint8_t)(reg >> 8), (uint8_t)reg };

	for (unsigned go = 0; go < PM8008_GOES; go++) {
		if (camera_i2c(&camera_pmic_bus, address, where, 2, values, count)) {
			camera_pm8008_retries += go;
			return true;
		}
		wait_ms(1);
	}
	camera_pm8008_retries += PM8008_GOES;
	return false;
}

/* The registers the PM8008i may be written in: the chip enable, and the set point, mode and enable of the sensor's LDOs. */
bool
camera_pm8008_put(uint8_t address, uint16_t reg, uint8_t value, bool force)
{
	uint8_t out[3] = { (uint8_t)(reg >> 8), (uint8_t)reg, value }, back = 0xff;
	uint16_t base = reg & 0xff00, offset = reg & 0xff;
	bool allowed = (address == PM8008_CHIP && reg == MISC_CHIP_ENABLE) ||
	    (address == PM8008_REGULATORS && base >= LDO_BASE(1) && base <= LDO_BASE(7) &&
	    sensor_ldo((base - LDO_BASE(1)) / 0x100 + 1, 0) &&
	    (offset == LDO_MODE_CTL1 || offset == LDO_ENABLE || offset == LDO_VSET_LB || offset == LDO_VSET_UB));

	if ((camera_broken && !force) || !allowed) {
		camera_give_up(allowed ? "a write to the PM8008i after a fault" : "a PM8008i register that is not to be written");
		return false;
	}
	/*
	 * (only the bits the register keeps: MODE_CTL1 has three, the enable one -- a mode written as 0xff, from a read of
	 * all ones that was no answer, reads back 0x07, and ended the camera for the run as it opened, 28.11)
	 */
	const uint8_t kept = address == PM8008_REGULATORS && offset == LDO_MODE_CTL1 ? 0x07 :
	    address == PM8008_REGULATORS && offset == LDO_ENABLE ? 0x80 : 0xff;

	for (unsigned go = 0; go < PM8008_GOES; go++) {
		if (camera_i2c(&camera_pmic_bus, address, out, 3, NULL, 0) && camera_pm8008_get(address, reg, &back, 1) &&
		    back != 0xff &&
		    (back & kept) == (value & kept)) {
			camera_pm8008_retries += go;
			return true;
		}
		wait_ms(1);
	}
	say("camera: PM8008i 0x%02x:0x%04x <- 0x%02x: %s (reads 0x%02x), %u goes\n", address, reg, value, back == 0xff ? "no answer" :
	    "does not read back", back, PM8008_GOES);
	camera_give_up("a write to the PM8008i that failed");
	return false;
}

void
camera_show_ldo(unsigned n)
{
	uint8_t status = 0, vset[2] = { 0, 0 }, mode = 0, enable = 0;

	if (camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_STATUS1), &status, 1) &&
	    camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_VSET_LB), vset, 2) &&
	    camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_MODE_CTL1), &mode, 1) &&
	    camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_ENABLE), &enable, 1)) {
		say("camera: PM8008i LDO%u: status 0x%02x (%sready%s, mode %u), set to %u mV, mode control 0x%02x, enable 0x%02x\n", n,
		    status, status & 0x80 ? "" : "not ", status & 0x20 ? ", OVER-CURRENT" : "", status & 3, vset[1] << 8 | vset[0],
		    mode,
		    enable);
	} else {
		say("camera: PM8008i LDO%u: no answer\n", n);
	}
}

static bool ldo_was_on[PM8008_LDOS + 1];
bool camera_ldo_switched[PM8008_LDOS + 1];      /* (by the LDO's number: [0] is not used) */

/*
 * An LDO on as Android's regulator framework puts it on (set point, load -> normal mode, enable),
 * then ready within 10 tries of the driver's wait, and not over its current. The PM8008i has seven,
 * LDO1 to LDO7: another number (a board's, not to be trusted past what tools/boards.py checks) is
 * refused before anything is read, written or remembered of it.
 */
bool
camera_ldo_on(unsigned n, unsigned mv)
{
	uint16_t base = (uint16_t)LDO_BASE(n);
	uint8_t enable = 0, mode = 0, status = 0;

	if (n < 1 || n > PM8008_LDOS) {
		say("camera: PM8008i LDO%u: the chip has LDO1 to LDO%u\n", n, PM8008_LDOS);
		camera_give_up("an LDO the PM8008i has not");
		return false;
	}
	if (!sensor_ldo(n, mv)) {
		camera_give_up("a voltage that is not Android's");
		return false;
	}
	/*
	 * (a byte of all ones is no answer on this bus, not the register -- see below: asked again. Taken as it came, an
	 * enable of 0xff said the LDO was on already, and a mode of 0xff was written back as one)
	 */
	bool answered = false;

	for (int go = 0; go < 4 && !answered; go++) {
		answered = camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_ENABLE), &enable, 1) &&
		    camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_MODE_CTL1), &mode, 1) && enable != 0xff && mode != 0xff;
		if (!answered) {
			wait_ms(1);
		}
	}
	if (!answered) {
		camera_give_up("a PM8008i that does not answer");
		return false;
	}
	ldo_was_on[n] = enable & 0x80;
	if (ldo_was_on[n]) {
		say("camera: PM8008i LDO%u was on already: left as it is\n", n);
		return true;
	}
	if (!camera_pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_VSET_LB), (uint8_t)mv, false) ||
	    !camera_pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_VSET_UB), (uint8_t)(mv >> 8), false) ||
	    !camera_pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_MODE_CTL1), (uint8_t)7, false)) {   /* (normal mode: the three bits the register has) */
		return false;
	}
	camera_ldo_switched[n] = true;
	if (!camera_pm8008_put(PM8008_REGULATORS, (uint16_t)(base + LDO_ENABLE), (uint8_t)(enable | 0x80), false)) {
		return false;
	}
	for (int tries = 0, allones = 0; tries < 10; tries++) {
		spin_us(20 + mv * 1000 / 38400 + 1);   /* the driver's wait: 20 us and the set point at the stepper's 38.4 mV/us */
		if (!camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_STATUS1), &status, 1)) {
			camera_give_up("a PM8008i that does not answer");
			return false;
		}
		/*
		 * A byte with every bit set is not a status: a good one reads 0x87, and the bits between
		 * "ready" and the mode are not used. It is what this bus reads when the PM8008i has not
		 * answered properly, as it does for a few goes right after the front camera's rails have
		 * gone down -- and it was read as an over-current, which switched the camera off for the
		 * rest of the run just as Camera.app went back to the wide camera. Ask again.
		 */
		if (status == 0xff) {
			if (allones++ == 0) {
				say("camera: PM8008i LDO%u: a status of all ones, which is no answer: asking again\n", n);
			}
			continue;
		}
		if (status & 0x20) {
			uint8_t again = 0;

			/* as healthy() does while it runs: an over-current counts when it is still there */
			wait_ms(2);
			if (camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(base + LDO_STATUS1), &again, 1) && !(again & 0x20)) {
				say("camera: PM8008i LDO%u: status 0x%02x, and 0x%02x when asked again\n", n, status, again);
				status = again;
			} else {
				say("camera: PM8008i LDO%u reports over-current (status 0x%02x)\n", n, status);
				camera_give_up("an LDO over its current");
				return false;
			}
		}
		if (status & 0x80) {
			say("camera: PM8008i LDO%u on at %u mV (status 0x%02x)\n", n, mv, status);
			return true;
		}
	}
	say("camera: PM8008i LDO%u not ready (status 0x%02x)\n", n, status);
	camera_give_up(status == 0xff ? "a PM8008i whose status is all ones" : "an LDO that is not ready");
	return false;
}

void
camera_ldo_off(unsigned n)
{
	uint8_t enable = 0;

	if (n < 1 || n > PM8008_LDOS || !camera_ldo_switched[n]) {
		return;                 /* (one past the seventh was never switched on: ldo_on() refuses it) */
	}
	if (camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_ENABLE), &enable, 1) &&
	    camera_pm8008_put(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_ENABLE), (uint8_t)(enable & ~0x80), true)) {
		camera_ldo_switched[n] = false;
		say("camera: PM8008i LDO%u off\n", n);
	} else {
		say("camera: PM8008i LDO%u COULD NOT BE SWITCHED OFF\n", n);
	}
}
