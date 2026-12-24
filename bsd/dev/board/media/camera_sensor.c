/*
 * A sensor of the camera worked with: its tables read out of its module file (Android's, as userland/components/camera/tools/camsensor.py
 * lays them out),
 * powered up and down as they say, its chip ID asked for, its registers written, its exposure set, and the lens motor of the one that
 * has one.
 */
#include "camera.h"

/* ---- the sensor's tables, its power and its ID ---------------------------------------------------------- */

const struct camera_tab_head *camera_tab;
const struct camera_tab_mode *camera_tab_modes;

/* the sensor the rest works on: its descriptor, its CCI master's pins (its tables are loaded afresh: ctab_load()) */
void
camera_select_sensor(unsigned i)
{
	camera_hw_index = i;
	camera_hw = &camera_sensors[i];
	camera_cci_bus.name = camera_hw->bus_name;
	camera_cci_bus.pins.sda = camera_hw->sda;
	camera_cci_bus.pins.scl = camera_hw->scl;
	camera_tab = NULL;
}
static const uint8_t *ctab_power, *ctab_tables;
static uint64_t ctab_size;

bool
camera_tab_load(void)
{
	const uint8_t *at, *end;

	camera_tab = (const struct camera_tab_head *)darwin_image_file("fw", camera_hw->tab, &ctab_size, NULL);
	if (camera_tab == NULL || ctab_size < sizeof(*camera_tab) || memcmp(camera_tab->magic, "RWCTAB02", 8) != 0 ||
	    camera_tab->modes == 0 || camera_tab->modes > 16) {
		say("camera: no %s (RWCTAB02) in fw/ of the small image (made from fw-camera/ when it is built)\n", camera_hw->tab);
		camera_tab = NULL;
		return false;
	}
	end = (const uint8_t *)camera_tab + ctab_size;
	camera_tab_modes = (const struct camera_tab_mode *)(camera_tab + 1);
	ctab_power = (const uint8_t *)(camera_tab_modes + camera_tab->modes);
	at = ctab_power;
	for (int p = 0; p < 2; p++) {
		if (at + 12 > end) {
			camera_tab = NULL;
			return false;
		}
		at += 12 + *(const uint32_t *)(at + 8) * sizeof(struct camera_tab_entry);
	}
	ctab_tables = at;
	if (ctab_tables + 4 > end) {
		camera_tab = NULL;
		return false;
	}
	say("camera: the %s sensor's tables: slave %#x, chip ID %#x at %#x, lanes %#x, %u modes, %u tables\n", camera_hw->name,
	    camera_tab->slave,
	    camera_tab->id, camera_tab->id_address, camera_tab->lane_assign, camera_tab->modes, *(const uint32_t *)ctab_tables);
	for (uint32_t m = 0; m < camera_tab->modes; m++) {
		const struct camera_tab_mode *o = &camera_tab_modes[m];

		say("camera:   mode %u: %ux%u at %u,%u, %u %s, settle %u, pixel clock %u, line %u, frame %u, %u.%03u frames/s\n", m,
		    o->width,
		    o->height, o->x, o->y, o->lanes, o->cphy ? "trio(s), C-PHY" : "lane(s), D-PHY", o->settle, o->pixel_clock,
		    o->line_length, o->frame_length, o->fps_milli / 1000, o->fps_milli % 1000);
	}
	return true;
}

static const struct camera_tab_entry *
ctab_block(const uint8_t *at, uint32_t blocks, const char *name, uint32_t *count)
{
	const uint8_t *end = (const uint8_t *)camera_tab + ctab_size;

	for (uint32_t t = 0; t < blocks && at + 12 <= end; t++) {
		uint32_t n = *(const uint32_t *)(at + 8);

		if (strncmp((const char *)at, name, 8) == 0 && at + 12 + n * sizeof(struct camera_tab_entry) <= end) {
			*count = n;
			return (const struct camera_tab_entry *)(at + 12);
		}
		at += 12 + n * sizeof(struct camera_tab_entry);
	}
	*count = 0;
	return NULL;
}

const struct camera_tab_entry *
camera_tab_find(const char *name, uint32_t *count)
{
	return camera_tab == NULL ? NULL : ctab_block(ctab_tables + 4, *(const uint32_t *)ctab_tables, name, count);
}

uint8_t
camera_sensor_address(void)
{
	return (uint8_t)(camera_tab->slave >> 1);    /* (the module file's is the 8-bit one) */
}

static bool chip_enable_switched, powered, reset_driven;

/*
 * The pins of the GPIO-switched supplies as they were found, and whether each was switched: one each of the
 * sensor's VANA, VDIG and VIO (supply_gpio()). A sensor may have more than one so switched (tools/boards.py takes
 * any of the three as a pin, each its own): with one record for all, the second switched on wrote over what was
 * found of the first, the first was put back as the second had been found, and the second was left on.
 */
static uint32_t found_supply_cfg[3], found_supply_io[3];
static bool supply_gpio_switched[3];

static unsigned
supply_gpio(const struct darwin_camera_supply *s)
{
	return s == &camera_hw->vana ? 0 : s == &camera_hw->vdig ? 1 : 2;
}

/*
 * A GPIO-switched supply (the wide sensor's VANA, the ultra-wide's VDIG): the pin a high output (GPIO, no pull, 2 mA:
 * cam_sensor_active_*).
 */
static bool
supply_on(const struct darwin_camera_supply *s)
{
	if (s->kind == DARWIN_SUPPLY_LDO) {
		return camera_ldo_on(s->ldo, s->mv);
	}
	if (s->kind == DARWIN_SUPPLY_GPIO) {
		unsigned which = supply_gpio(s);

		if (s->gpio >= TLMM_SIZE / 0x1000) {
			/* (tools/boards.py says 0 to 255; the table is not trusted past it) */
			camera_give_up("a supply's pin past the pins there are");
			return false;
		}
		found_supply_cfg[which] = rd(GPIO_CFG(s->gpio));
		found_supply_io[which] = rd(GPIO_IO(s->gpio));
		supply_gpio_switched[which] = true;
		wr(GPIO_IO(s->gpio), 2);
		wr(GPIO_CFG(s->gpio), CFG_OUTPUT | CFG_DRIVE_MA(2));
		if ((rd(GPIO_CFG(s->gpio)) & 0x3ff) != (CFG_OUTPUT | CFG_DRIVE_MA(2)) || !(rd(GPIO_IO(s->gpio)) & 2)) {
			camera_give_up("a supply's pin that does not read back");
			return false;
		}
		spin_us(s->ramp_us);
		say("camera: gpio%u high: the fixed %u.%u V regulator on\n", s->gpio, s->mv / 1000, s->mv % 1000 / 100);
		return true;
	}
	camera_give_up("a supply this sensor does not have");
	return false;
}

static void
supply_off(const struct darwin_camera_supply *s)
{
	if (s->kind == DARWIN_SUPPLY_LDO) {
		camera_ldo_off(s->ldo);
	} else if (s->kind == DARWIN_SUPPLY_GPIO && supply_gpio_switched[supply_gpio(s)]) {
		unsigned which = supply_gpio(s);

		wr(GPIO_IO(s->gpio), 0);
		spin_us(10);
		wr(GPIO_IO(s->gpio), found_supply_io[which] & 2);
		wr(GPIO_CFG(s->gpio), found_supply_cfg[which]);
		supply_gpio_switched[which] = false;
		say("camera: gpio%u back as it was found: the fixed regulator off\n", s->gpio);
	}
}

void
camera_sensor_delay(uint32_t us)
{
	if (us >= 1000) {
		wait_ms(us / 1000);
		us %= 1000;
	}
	spin_us(us);
}

/* One step of the module file's power sequence (`up': part of the power-up, where a fault stops it). */
static bool
power_step(const struct camera_tab_entry *e, bool up)
{
	const struct darwin_camera_supply *s = e->address == 1 ? &camera_hw->vana : e->address == 2 ? &camera_hw->vdig
	    : e->address == 3 ? &camera_hw->vio : NULL;

	switch (e->address) {
	case 8:
		reset_driven = true;
		camera_reset_pin(e->data != 0);
		break;
	case 0:
		if (e->data != 0 && e->data != 19200 && e->data != 24000) {
			camera_give_up("an MCLK rate not known here");
			return false;
		}
		if (e->data != 0) {
			if (!up || !camera_gdsc_on() || !camera_mclk_on(e->data)) {
				return false;
			}
		} else {
			camera_mclk_off();
		}
		break;
	case 1: case 2: case 3:
		if (s->kind == DARWIN_SUPPLY_NONE) {
			camera_give_up("a supply the device tree does not give this sensor");
			return false;
		}
		if (e->data != 0) {
			if (!up || !supply_on(s)) {
				return false;
			}
		} else {
			supply_off(s);
		}
		break;
	default:
		say("camera: a power step of kind %u, which this does not know\n", e->address);
		camera_give_up("a power sequence not understood");
		return false;
	}
	camera_sensor_delay(e->delay_us);
	return true;
}

/* Everything that was switched on, off again: the module file's power-down, then the rest as it was found. */
void
camera_power_down(void)
{
	bool was = powered || camera_mclk_switched || camera_gdsc_switched || reset_driven || chip_enable_switched ||
	    camera_pgpio_changed || supply_gpio_switched[0] || supply_gpio_switched[1] || supply_gpio_switched[2];
	uint32_t count = 0;
	const struct camera_tab_entry *e = camera_tab != NULL ? ctab_block(ctab_power, 2, "pwrdn", &count) : NULL;

	for (unsigned n = 1; n <= PM8008_LDOS; n++) {
		was |= camera_ldo_switched[n];
	}
	if (!was) {
		return;
	}
	say("camera: powering down\n");
	for (uint32_t i = 0; e != NULL && i < count; i++) {
		(void)power_step(&e[i], false);
	}
	/* (whatever the sequence did not reach) */
	camera_mclk_off();
	if (reset_driven) {
		camera_reset_pin(false);
	}
	supply_off(&camera_hw->vio);
	supply_off(&camera_hw->vana);
	supply_off(&camera_hw->vdig);
	camera_gdsc_off();
	/*
	 * The PM8008i itself stays as it is between one use of the camera and the next: out of reset and
	 * enabled, with its LDOs off (they are switched above). Put back into reset it does come out
	 * again -- it answers for its revision at 0x08 -- but its regulators are deaf from then on (a
	 * write to 0x09 reads back 0xff), and the camera is gone for the rest of the run. It is put back
	 * as it was found when the kernel leaves (darwin_camera_quiesce), which is where Android gets
	 * the phone back.
	 */
	if (camera_leaving && chip_enable_switched) {
		uint8_t enable = 0;

		if (camera_pm8008_get(PM8008_CHIP, MISC_CHIP_ENABLE, &enable, 1) &&
		    camera_pm8008_put(PM8008_CHIP, MISC_CHIP_ENABLE, (uint8_t)(enable & ~1), true)) {
			say("camera: the PM8008i's chip enable back off\n");
		} else {
			say("camera: the PM8008i's chip enable COULD NOT BE PUT BACK\n");
		}
		chip_enable_switched = false;
	}
	if (camera_leaving && camera_pgpio_changed) {
		uint8_t now[5] = { 0 };
		bool all = camera_pgpio_read_all(now);

		for (int i = 4; all && i >= 0; i--) {
			if (now[i] != camera_pgpio_found_regs[i]) {
				all &= camera_pgpio_put(camera_pgpio_which[i], camera_pgpio_found_regs[i], true);
			}
		}
		say("camera: the PM8008i's reset GPIO %s\n", all ? "back as it was found" : "COULD NOT BE PUT BACK");
		camera_pgpio_changed = false;
	}
	if (reset_driven && camera_pins_found) {
		wr(GPIO_IO(camera_hw->reset), camera_found_reset_io & 2);
		wr(GPIO_CFG(camera_hw->reset), camera_found_reset_cfg);
		reset_driven = false;
	}
	powered = false;
	if (camera_pm8008_retries != 0) {
		say("camera: powered down (the PM8008i needed %llu more goes on its I2C)\n", camera_pm8008_retries);
	} else {
		say("camera: powered down\n");
	}
}

/* The PM8008i out of reset (its reset pin as Android drives it) and enabled. */
static bool
pm8008_up(void)
{
	uint8_t regs[5], revid[4] = { 0 }, enable = 0;

	if (!camera_pgpio_read_all(regs)) {
		camera_give_up("the PM8008i's reset GPIO cannot be read");
		return false;
	}
	if (!camera_pgpio_changed) {           /* (as Android left it, which is what the run's end puts back) */
		memcpy(camera_pgpio_found_regs, regs, sizeof(regs));
	}
	if (!camera_pgpio_active(regs)) {
		uint8_t want[5] = { (uint8_t)(regs[0] & ~7), (uint8_t)((regs[1] & ~7) | 5), (uint8_t)((regs[2] & ~3) | 1), 0x80,
			            (uint8_t)(regs[4] | 0x80) };

		say("camera: the PM8008i is held in reset (GPIO 3 vin, pull, mode, source, enable: %02x %02x %02x %02x %02x): let out as "
		    "Android lets it out\n", regs[0], regs[1], regs[2], regs[3], regs[4]);
		camera_pgpio_changed = true;
		for (int i = 0; i < 5; i++) {
			/* (only what differs, in the order Android's pinctrl driver writes them: the enable last) */
			if (want[i] != regs[i] && !camera_pgpio_put(camera_pgpio_which[i], want[i], false)) {
				return false;
			}
		}
		wait_ms(5);
	}
	if (!camera_pm8008_get(PM8008_CHIP, REVID_BASE, revid, 4)) {
		camera_give_up("the PM8008i does not answer");
		return false;
	}
	say("camera: the PM8008i answers: revision %02x %02x %02x %02x\n", revid[0], revid[1], revid[2], revid[3]);
	/* (all ones is no answer on this bus: asked again -- see ldo_on) */
	bool answered = false;

	for (int go = 0; go < 4 && !answered; go++) {
		answered = camera_pm8008_get(PM8008_CHIP, MISC_CHIP_ENABLE, &enable, 1) && enable != 0xff;
		if (!answered) {
			wait_ms(1);
		}
	}
	if (!answered) {
		camera_give_up("the PM8008i does not answer");
		return false;
	}
	if (!(enable & 1)) {
		if (!camera_pm8008_put(PM8008_CHIP, MISC_CHIP_ENABLE, (uint8_t)(enable | 1), false)) {
			return false;
		}
		chip_enable_switched = true;
		say("camera: the PM8008i's chip enabled\n");
	}
	return true;
}

/* The module file's power-up, step by step. */
bool
camera_power_up(void)
{
	uint32_t count = 0;
	const struct camera_tab_entry *e = camera_tab != NULL ? ctab_block(ctab_power, 2, "pwrup", &count) : NULL;

	if (e == NULL) {
		camera_give_up("no power sequence");
		return false;
	}
	powered = true;
	if (!pm8008_up()) {
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (!power_step(&e[i], true)) {
			return false;
		}
	}
	say("camera: the %s sensor powered up (%u steps)\n", camera_hw->name, count);
	return true;
}

bool
camera_read_chip_id(void)
{
	uint8_t where[2] = { (uint8_t)(camera_tab->id_address >> 8), (uint8_t)camera_tab->id_address }, id[4] = { 0, 0, 0, 0 };
	unsigned out = camera_tab->address_bytes == 2 ? 2 : 1,
	    in = camera_tab->data_bytes >= 1 && camera_tab->data_bytes <= 4 ? camera_tab->data_bytes : 2;
	uint32_t chip = 0;

	/*
	 * The first word asked of the sensor after its supplies have come up. Powered up again within a
	 * run -- the capture graph stops and starts the stream as the application reconfigures its
	 * session -- it is not always ready by the time the power sequence's own waits are over, and one
	 * unanswered transfer used to end the camera for the rest of the run. It is asked again, for as
	 * long as the sensor's own data sheet would have it waiting.
	 */
	unsigned go;

	for (go = 0; go < 20; go++) {
		if (camera_i2c(&camera_cci_bus, camera_sensor_address(), out == 2 ? where : where + 1, out, id, in)) {
			break;
		}
		wait_ms(2);
	}
	if (go == 20) {
		say("camera: the %s sensor does not answer at 0x%02x\n", camera_hw->name, camera_sensor_address());
		return false;
	}
	if (go != 0) {
		say("camera: the %s sensor answered at 0x%02x after %u more goes (%u ms)\n", camera_hw->name, camera_sensor_address(),
		    go, go * 2);
	}
	for (unsigned i = 0; i < in; i++) {
		chip = chip << 8 | id[i];
	}
	say("camera: the %s sensor's chip ID: 0x%04x (%s)\n", camera_hw->name, chip,
	    (chip & camera_tab->id_mask) == (camera_tab->id & camera_tab->id_mask) ? "as Android expects" : "NOT what Android expects");
	return (chip & camera_tab->id_mask) == (camera_tab->id & camera_tab->id_mask);
}

/*
 * While powered up: the LDOs switched on still ready and not over their current. An over-current is
 * asked again 2 ms on before it counts: the lens motor's moves show one on LDO5 for an instant (at a
 * move of a few hundred steps, now and then), and the camera went on as before every time it was not
 * looked at then. And a status of all ones or all zeros is a read that went wrong on the bit-banged bus,
 * not the chip's (0xff, every bit, over-current included), asked again too. What counts is a state
 * still there at three looks in a row, some three seconds of frames: taken at the first look, an
 * LDO5 status of 0xbf and then 0xff ended the camera after a minute of the Camera app's preview
 * (28.11), the chip well again at the next look.
 */
#define LDO_BAD_LOOKS   3

static unsigned ldo_bad[8];

bool
camera_healthy(void)
{
	for (unsigned n = 1; n <= PM8008_LDOS; n++) {
		uint8_t status = 0;
		bool read = false;

		if (!camera_ldo_switched[n]) {
			continue;
		}
		for (int look = 0; look < 3; look++) {
			read = camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_STATUS1), &status, 1) &&
			    status != 0xff && status != 0;
			if (read && (status & 0x80) && !(status & 0x20)) {
				break;
			}
			if (look < 2) {
				say("camera: PM8008i LDO%u: status 0x%02x%s, asked again\n", n, status,
				    read ? "" : " (a read gone wrong)");
				wait_ms(2);
			}
		}
		if (!read || !(status & 0x80) || (status & 0x20)) {
			if (++ldo_bad[n] < LDO_BAD_LOOKS) {
				say("camera: PM8008i LDO%u: status 0x%02x%s (%u look(s) so)\n", n, status,
				    read ? "" : ", no good read", ldo_bad[n]);
				continue;
			}
			say("camera: PM8008i LDO%u: status 0x%02x, %u looks in a row\n", n, status, ldo_bad[n]);
			camera_give_up("an LDO that is no longer well");
			return false;
		}
		ldo_bad[n] = 0;
	}
	return true;
}

/* ---- the sensor written to: its tables, its exposure, its lens ------------------------------------------- */

/* One of the sensor's tables written in order, as Android's sensor driver writes it. */
bool
camera_sensor_table(const char *name)
{
	uint32_t count;
	const struct camera_tab_entry *e = camera_tab_find(name, &count);

	if (e == NULL) {
		say("camera: the tables have no \"%s\"\n", name);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint8_t out[4];
		unsigned n = 0;

		if (e[i].operation != 0 || e[i].address_bytes < 1 || e[i].address_bytes > 2 || e[i].data_bytes < 1 ||
		    e[i].data_bytes > 2) {
			say("camera: \"%s\" %u: an operation not known here (%u, %u/%u bytes)\n", name, i, e[i].operation,
			    e[i].address_bytes, e[i].data_bytes);
			camera_give_up("a sensor table not understood");
			return false;
		}
		if (e[i].address_bytes == 2) {
			out[n++] = (uint8_t)(e[i].address >> 8);
		}
		out[n++] = (uint8_t)e[i].address;
		if (e[i].data_bytes == 2) {
			out[n++] = (uint8_t)(e[i].data >> 8);
		}
		out[n++] = (uint8_t)e[i].data;
		if (camera_broken || !camera_i2c(&camera_cci_bus, camera_sensor_address(), out, n, NULL, 0)) {
			say("camera: \"%s\" %u: %#x <- %#x not acknowledged\n", name, i, e[i].address, e[i].data);
			camera_give_up("a sensor write nobody acknowledged");
			return false;
		}
		if (e[i].delay_us != 0) {
			spin_us(e[i].delay_us > 100000 ? 100000 : e[i].delay_us);
		}
	}
	say("camera: the sensor's \"%s\": %u writes\n", name, count);
	return true;
}

/*
 * The exposure. The OV02B10's module file has a table that sets it (page 1: analog gain 0x22, the
 * frame's extra lines 0x14/0x15, the exposure in lines 0x0e/0x0f, 0x9b, then 0xfe = 2 to apply it;
 * "holdon" here), written as Android's camera stack writes its first one; the S5KHM2SD's starts as
 * its tables leave it. Boot-args for a look in other light, written the sensor's way: cam_shutter=
 * LINES, cam_gain=N (OV02B10: 0x22, 16 is 1x; S5KHM2SD: 0x0204, 32 is 1x), cam_vblank=LINES (the
 * frame that much longer: OV02B10 0x14/0x15; S5KHM2SD 0x0340, the frame length, by as many lines),
 * the S5KHM2SD's between its group hold on and off (0x0104, its "holdon"/"holdoff" tables). The
 * other two sensors (the S5K4H7 has the SMIA registers too) start as their tables leave them; the
 * boot-args are for the macro and the wide one.
 */
bool
camera_sensor_write(uint16_t address, uint16_t value, bool sixteen)
{
	uint8_t out[4] = { (uint8_t)(address >> 8), (uint8_t)address, (uint8_t)(value >> 8), (uint8_t)value };

	if (camera_hw->regs == CAMERA_REGS_OV_PAGED) {
		out[0] = (uint8_t)address;
		out[1] = (uint8_t)value;
		return camera_i2c(&camera_cci_bus, camera_sensor_address(), out, 2, NULL, 0);
	}
	return sixteen ? camera_i2c(&camera_cci_bus, camera_sensor_address(), out, 4, NULL, 0) :
	       camera_i2c(&camera_cci_bus, camera_sensor_address(), (uint8_t[]){ out[0], out[1], out[3] }, 3, NULL, 0);
}

/*
 * The wide camera's lens: a voice-coil motor driven by a Dongwoon DW9800 on the sensor's own I2C at
 * 0x0c (the module file's actuatorDriver, "<phone>_sunny_s5khm2sd_dw9800_wide"), powered by the
 * PM8350C's L9 (the device tree's actuator0: cam_vaf at 2.8 V, a regulator the SD card's slot has as
 * its vdd too; RPMh's "ldoc9"). The module file's initialisation, as it is: 0x02 = 0x01 (power down),
 * 0x02 = 0x00 and 1 ms, 0x02 = 0x02 (ring control), 0x06 = 0x40 (SAC3), 0x07 = 0x07 (its timing), the
 * position 0x190 and 20 ms, then 0x12c. The position is ten bits, 0x03 (the high two) and 0x04 written
 * together (its registerParam). Those registers only are written. A sensor without focus-motor has a
 * fixed lens. When the motor does not answer, its supply (the sensor node's focus-supply) is switched
 * on (and back off at the end) and it is asked again; at the end the lens is let down to 0 and the chip
 * powered down.
 */
#define AF_ADDRESS              0x0c
#define AF_CONTROL              0x02            /* [0] power down, [1] ring control */
#define AF_POSITION             0x03            /* and 0x04: ten bits */
#define AF_MODE                 0x06
#define AF_TIMING               0x07

/*
 * the lens motor's supply while a vote of ours for it may be in force: RPMh's address (another sensor may be chosen before it is given
 * back)
 */
static uint32_t vaf_voted;
static const char *vaf_name;
uint32_t camera_af_position = DARWIN_CAMERA_NO_FOCUS;

/* (a look, for now: what the LDOs say after the motor does something; said only when not all is well) */
static void
af_look(const char *when)
{
	for (unsigned n = 1; n <= PM8008_LDOS; n++) {
		uint8_t status = 0;

		if (camera_ldo_switched[n] && camera_pm8008_get(PM8008_REGULATORS, (uint16_t)(LDO_BASE(n) + LDO_STATUS1), &status, 1) &&
		    (status & 0xb8) != 0x80) {
			say("camera: %s: PM8008i LDO%u status 0x%02x\n", when, n, status);
		}
	}
}

static bool
af_write(uint8_t reg, uint16_t value)
{
	uint8_t out[3] = { reg, (uint8_t)value, 0 };

	if (reg != AF_CONTROL && reg != AF_POSITION && reg != AF_MODE && reg != AF_TIMING) {
		return false;
	}
	if (reg == AF_POSITION) {
		out[1] = (uint8_t)(value >> 8 & 3);
		out[2] = (uint8_t)value;
	}
	return camera_i2c(&camera_cci_bus, AF_ADDRESS, out, reg == AF_POSITION ? 3 : 2, NULL, 0);
}

/*
 * The lens motor's supply (the sensor node's focus-supply) on in high power mode, or given back. True: RPMh has said done. The vote
 * is marked (vaf_voted) once it was sent, answered or not, and the mark goes only when RPMh has said done to its withdrawal:
 * af_down() asks again, at the latest at the run's end.
 */
static bool
vaf(bool on)
{
	const struct darwin_camera_sensor *wired = &darwin_board()->cameras.sensors[camera_hw_index];
	const char *problem;

	if (!on) {
		if (vaf_voted == 0) {
			return true;    /* (nothing of ours to give back) */
		}
		problem = darwin_soc_regulator_off(&vaf_voted, camera_leaving);
		say("camera: the lens motor's %s given back: %s\n", vaf_name, problem == NULL ? "done" : problem);
		return problem == NULL;
	}
	if (wired->focus_supply[0] == 0) {
		say("camera: the board names no supply for the lens motor (focus-supply)\n");
		return false;
	}
	problem = darwin_soc_regulator_on(wired->focus_supply, wired->focus_mv, &vaf_voted);
	vaf_name = wired->focus_supply;
	say("camera: the lens motor's %s on, %u mV: %s\n", vaf_name, wired->focus_mv, problem == NULL ? "done" : problem);
	return problem == NULL;
}

void
camera_af_up(bool sensor_frames)
{
	camera_af_position = DARWIN_CAMERA_NO_FOCUS;
	if (!camera_hw->focus_motor || !sensor_frames) {
		return;
	}
	if (!af_write(AF_CONTROL, 0x01)) {
		say("camera: the lens motor (DW9800 at 0x0c) does not answer: its supply on\n");
		if (!vaf(true)) {
			/* (sent but not answered, it may be in force: given back; nothing when it was not sent) */
			(void)vaf(false);
			return;
		}
		wait_ms(2);
		af_look("the lens motor's supply on");
		if (!af_write(AF_CONTROL, 0x01)) {
			say("camera: the lens motor does not answer with its supply on either: no focus in this session\n");
			(void)vaf(false);
			return;
		}
	}
	if (!af_write(AF_CONTROL, 0x00)) {
		goto failed;
	}
	wait_ms(1);
	if (!af_write(AF_CONTROL, 0x02) || !af_write(AF_MODE, 0x40) || !af_write(AF_TIMING, 0x07) || !af_write(AF_POSITION, 0x190)) {
		goto failed;
	}
	wait_ms(20);
	if (!af_write(AF_POSITION, 0x12c)) {
		goto failed;
	}
	camera_af_position = 0x12c;
	af_look("the lens motor initialised");
	say("camera: the lens motor (DW9800) is up, the lens at %u\n", camera_af_position);
	return;
failed:
	say("camera: the lens motor stopped answering during its initialisation: no focus in this session\n");
}

void
camera_af_move(uint32_t position)
{
	if (camera_af_position == DARWIN_CAMERA_NO_FOCUS) {
		return;
	}
	position = position > 1023 ? 1023 : position;
	if (position != camera_af_position && af_write(AF_POSITION, (uint16_t)position)) {
		char when[48];

		snprintf(when, sizeof(when), "the lens from %u to %u", camera_af_position, position);
		camera_af_position = position;
		af_look(when);
	}
}

void
camera_af_down(void)
{
	if (camera_af_position != DARWIN_CAMERA_NO_FOCUS) {
		/* down in steps, not to knock the lens against its stop */
		while (camera_af_position > 0) {
			uint32_t was = camera_af_position;

			camera_af_move(camera_af_position > 48 ? camera_af_position - 48 : 0);
			if (camera_af_position == was) {
				break;
			}
			wait_ms(10);
		}
		(void)af_write(AF_CONTROL, 0x01);
		camera_af_position = DARWIN_CAMERA_NO_FOCUS;
	}
	if (vaf_voted != 0) {
		(void)vaf(false);
	}
}

bool
camera_exposure(const struct camera_tab_mode *mode)
{
	uint32_t shutter = 0, gain = 0, vblank = 0;
	bool ok;

	(void)PE_parse_boot_argn("cam_shutter", &shutter, sizeof(shutter));
	(void)PE_parse_boot_argn("cam_gain", &gain, sizeof(gain));
	(void)PE_parse_boot_argn("cam_vblank", &vblank, sizeof(vblank));
	if (camera_hw->regs == CAMERA_REGS_OV_PAGED && !camera_sensor_table("holdon")) {
		return false;
	}
	if (shutter == 0 && gain == 0 && vblank == 0) {
		return true;
	}
	if (!camera_hw->exposure) {
		say("camera: cam_shutter, cam_gain and cam_vblank have been tried on the OV02B10 and the S5KHM2SD: the %s one's "
		    "exposure is its tables'\n", camera_hw->name);
		return true;
	}
	vblank = vblank > 0x3fff ? 0x3fff : vblank;
	if (shutter > mode->frame_length + vblank - 40) {
		shutter = mode->frame_length + vblank - 40;     /* (within the frame's lines, as the sensors want) */
	}
	if (camera_hw->regs == CAMERA_REGS_OV_PAGED) {
		gain = gain > 0xf8 ? 0xf8 : gain;
		ok = camera_sensor_write(0xfd, 0x01, false) &&
		    (vblank == 0 || (camera_sensor_write(0x14, (uint16_t)(vblank >> 8), false) &&
		    camera_sensor_write(0x15, (uint16_t)(vblank & 0xff), false))) && (shutter == 0 ||
		    (camera_sensor_write(0x0e, (uint16_t)(shutter >> 8), false) &&
		    camera_sensor_write(0x0f, (uint16_t)(shutter & 0xff), false))) &&
		    (gain == 0 || camera_sensor_write(0x22, (uint16_t)gain, false)) && camera_sensor_write(0xfe, 0x02, false) &&
		    camera_sensor_write(0xfd, 0x00, false);
	} else {
		gain = gain > 0x1000 ? 0x1000 : gain;
		ok = camera_sensor_table("holdon") && (vblank == 0 ||
		    camera_sensor_write(0x0340, (uint16_t)(mode->frame_length + vblank), true)) &&
		    (shutter == 0 || camera_sensor_write(0x0202, (uint16_t)shutter, true)) && (gain == 0 ||
		    camera_sensor_write(0x0204, (uint16_t)gain, true)) && camera_sensor_table("holdoff");
	}
	if (!ok) {
		camera_give_up("a sensor write nobody acknowledged");
		return false;
	}
	say("camera: the exposure set to %u lines, gain %#x, %u extra lines a frame\n", shutter, gain, vblank);
	return true;
}
