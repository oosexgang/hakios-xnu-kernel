/*
 * A touch screen on SPI whose maker is found out by asking: Synaptics' TouchComm controllers (S3908, S3910 and their
 * family) and Novatek's NT36523, NT36672 and NT36675. For the feature "touch-spi", and started by itself on a board that
 * lists another controller on SPI when that one does not answer (board/drivers.c, darwin_touch_absent()): the same phone
 * is sold with one maker's panel or another's.
 *
 * Nothing is taken for a controller because it was expected: a Synaptics has to send its identity in its own framing, a
 * Novatek to hold a number of this file's table. The one the phone's device tree names is asked first (boot-arg
 * touch_maker=, from the loader). The protocols are board/synaptics_tcm.h and board/novatek_ts.h, the way to the
 * chip board/touch_spi_bus.h.
 *
 * A Synaptics starts its own firmware, from its flash. A Novatek has none: its firmware is the phone's, out of what the
 * loader read from the vendor partition (fw/), and is put in its memory at every start. Neither chip's flash is written.
 *
 * NOT SEEN ON A PHONE YET: written from the vendors' drivers and tested against models of the two chips
 * (workbench/touch_spi_test.c).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#define TOUCH_BUS_NAME          "touch"
#include "touch_spi_bus.h"          /* the pins, the supplies, the engine's clocks, a transfer, all of it off again */
#include "synaptics_tcm.h"
#include "novatek_ts.h"

extern const uint8_t *darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);   /* board/image.c */
extern const uint8_t *darwin_firmware_pack_file(uint32_t index, const char **name, uint64_t *size);

#define SPI_PIECE               2048            /* a longer write is made of pieces of this */
static uint8_t spi_tx[SPI_PIECE + 8], spi_rx[SPI_PIECE + 8];
static uint32_t flip, spi_hz = 9600000, trace;
static uint32_t panel_x, panel_y;               /* the largest coordinates: the controller's word, else the board's */
static struct { bool down; uint32_t x, y; } contact[TOUCH_CONTACTS];
static struct { uint32_t polls, reports, bad, positions; } seen;

/* spi_tx's first `length' bytes out, as many into spi_rx */
static bool
transfer(uint32_t length)
{
	bool done;

	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		return false;                   /* (the run's end has the bus) */
	}
	__atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
	done = spi_transfer(spi_tx, spi_rx, length);
	__atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
	sleep_us(100);
	return done;
}

static void
reset_pulse(uint32_t low_ms, uint32_t high_ms)
{
	if (HAS_RESET) {
		gpio_set(PIN_RESET, false);
		touch_sleep_ms(low_ms);
		gpio_output(PIN_RESET, true, PULL_UP, 8);
	}
	touch_sleep_ms(high_ms);
}

enum found { NOT_THERE, READY, UNUSABLE };      /* UNUSABLE: it is this maker's, and cannot be used (said why) */
enum looked { NOTHING, FRAME, NONSENSE, LOST };  /* LOST: it has to be started again */

/* ---- Synaptics ------------------------------------------------------------------------------------ */

#define TCM_FIRST_READ          64              /* a report of ten fingers whole, as a rule */
#define TCM_MESSAGE_MOST        (TCM_HEADER + TCM_CONFIG_MOST + 1)

static uint8_t tcm_payload[TCM_MESSAGE_MOST], tcm_layout[TCM_CONFIG_MOST];
static uint32_t tcm_length, tcm_layout_length, tcm_objects;

/* The next message: its code, its payload in tcm_payload. False: what was read is none. */
static bool
tcm_read(uint8_t *code)
{
	uint32_t have, length, whole;

	memset(spi_tx, 0xff, TCM_FIRST_READ);
	if (!transfer(TCM_FIRST_READ) || !tcm_header(spi_rx, code, &length)) {
		return false;
	}
	tcm_length = length;
	if (length == 0) {
		return true;
	}
	whole = length + 1;                     /* (the payload and the padding behind it) */
	if (whole > sizeof(tcm_payload)) {
		return false;
	}
	have = MIN(whole, TCM_FIRST_READ - TCM_HEADER);
	memcpy(tcm_payload, spi_rx + TCM_HEADER, have);
	/* the rest (but a padding alone, which the controller does not send by itself) */
	if (whole - have > 1) {
		memset(spi_tx, 0xff, whole - have + 2);
		if (!transfer(whole - have + 2) || spi_rx[0] != TCM_MARKER || spi_rx[1] != TCM_STATUS_CONTINUED) {
			return false;
		}
		memcpy(tcm_payload + have, spi_rx + 2, whole - have);
		have = whole;
	}
	return have < whole || tcm_payload[length] == TCM_PADDING;
}

/* A message with that code, waited for; the others that come meanwhile are passed over. False: none in that time. */
static bool
tcm_wait(uint8_t wanted, uint32_t ms)
{
	uint64_t until = now_us() + (uint64_t)ms * 1000;
	uint8_t code;
	bool late;

	do {
		late = now_us() >= until;       /* (before the look: one after the limit is still taken) */
		touch_sleep_ms(5);
		if (!tcm_read(&code)) {
			continue;
		}
		if (code == wanted) {
			return true;
		}
		if (wanted == TCM_STATUS_OK && code >= TCM_STATUS_FIRST_ERROR && code < TCM_REPORT_IDENTIFY) {
			return false;                   /* (the command was refused) */
		}
	} while (!late && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST));
	return false;
}

static bool
tcm_command(uint8_t command)
{
	spi_tx[0] = command;
	spi_tx[1] = spi_tx[2] = 0;              /* (none of those used here has a payload) */
	return transfer(3);
}

static enum found
synaptics_probe(void)
{
	struct tcm_identity who = { 0 };
	struct tcm_application app = { 0 };
	bool named;

	reset_pulse(20, 80);
	named = tcm_wait(TCM_REPORT_IDENTIFY, 200) || (tcm_command(TCM_IDENTIFY) && tcm_wait(TCM_STATUS_OK, 100));
	if (!named || !tcm_identity(tcm_payload, tcm_length, &who)) {
		return NOT_THERE;
	}
	printf("touch: Synaptics %s, firmware %u, mode %#x\n", who.part, who.build, who.mode);
	if (who.mode == TCM_MODE_HOST_DOWNLOAD || who.mode == TCM_MODE_TDDI_BOOTLOADER) {
		chip_drives_panel = true;       /* (one chip with the panel's driver: not left in reset) */
	}
	if (who.mode == TCM_MODE_BOOTLOADER || who.mode == TCM_MODE_TDDI_BOOTLOADER) {
		if (!tcm_command(TCM_RUN_APPLICATION) || !tcm_wait(TCM_REPORT_IDENTIFY, 1000) ||
		    !tcm_identity(tcm_payload, tcm_length, &who)) {
			printf("touch: Synaptics: its bootloader does not start the touch firmware\n");
			return UNUSABLE;
		}
	}
	if (who.mode != TCM_MODE_APPLICATION) {
		printf("touch: Synaptics: %s\n", who.mode == TCM_MODE_HOST_DOWNLOAD ?
		    "a chip without flash that waits for its firmware, which this driver does not send" : "its touch firmware does not run");
		return UNUSABLE;
	}
	for (unsigned attempt = 0; attempt < 10; attempt++) {
		if (tcm_command(TCM_GET_APPLICATION) && tcm_wait(TCM_STATUS_OK, 300) &&
		    tcm_application(tcm_payload, tcm_length, &app) && app.status == 0) {
			break;
		}
		app.max_x = 0;
		touch_sleep_ms(100);
	}
	if (app.max_x < 2 || app.max_y < 2) {
		printf("touch: Synaptics: the firmware does not get ready (status %#x)\n", app.status);
		return UNUSABLE;
	}
	if (!tcm_command(TCM_GET_REPORT_CONFIG) || !tcm_wait(TCM_STATUS_OK, 300) || tcm_length == 0 || tcm_length > sizeof(tcm_layout)) {
		printf("touch: Synaptics: it does not say how its reports are laid out\n");
		return UNUSABLE;
	}
	memcpy(tcm_layout, tcm_payload, tcm_length);
	tcm_layout_length = tcm_length;
	tcm_objects = app.max_objects;
	panel_x = app.max_x;
	panel_y = app.max_y;
	return READY;
}

static enum looked
synaptics_look(struct touch_frame *frame)
{
	uint8_t code;

	if (!tcm_read(&code)) {
		return NONSENSE;
	}
	if (code == TCM_REPORT_IDENTIFY) {
		return LOST;                    /* (it was reset; its layout is asked for again) */
	}
	if (code != TCM_REPORT_TOUCH) {
		return NOTHING;
	}
	return tcm_report(tcm_layout, tcm_layout_length, tcm_payload, tcm_length, tcm_objects, panel_x, panel_y, frame) ?
	    FRAME : NONSENSE;
}

/* ---- Novatek -------------------------------------------------------------------------------------- */

static const struct nvt_chip *nvt;
static const uint8_t *nvt_file;
static struct nvt_firmware nvt_parts;

static bool
nvt_window(uint32_t address)
{
	spi_tx[0] = NVT_WINDOW;
	spi_tx[1] = (uint8_t)(address >> 15);
	spi_tx[2] = (uint8_t)(address >> 7);
	return transfer(3);
}

static bool
nvt_write(uint32_t address, const uint8_t *data, uint32_t length)
{
	while (length != 0) {
		uint32_t piece = MIN(length, SPI_PIECE);

		if (!nvt_window(address)) {
			return false;
		}
		spi_tx[0] = (uint8_t)(NVT_WRITE | (address & 0x7f));
		memcpy(spi_tx + 1, data, piece);
		if (!transfer(piece + 1)) {
			return false;
		}
		address += piece;
		data += piece;
		length -= piece;
	}
	return true;
}

/* a number of so many bytes, the lowest first */
static bool
nvt_write_number(uint32_t address, uint32_t value, uint32_t bytes)
{
	uint8_t data[4] = { (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24) };

	return nvt_write(address, data, bytes);
}

static bool
nvt_read(uint32_t address, uint8_t *data, uint32_t length)
{
	if (!nvt_window(address)) {
		return false;
	}
	memset(spi_tx, 0, length + NVT_READ_PREFIX);
	spi_tx[0] = (uint8_t)(address & 0x7f);
	if (!transfer(length + NVT_READ_PREFIX)) {
		return false;
	}
	memcpy(data, spi_rx + NVT_READ_PREFIX, length);
	return true;
}

/* the chip stopped in its bootloader, where its memory can be read and written */
static bool
nvt_to_bootloader(void)
{
	uint32_t restart = WIRED->novatek_register[0] ? WIRED->novatek_register[0] : NVT_RESET_REGISTER;
	uint32_t fast = WIRED->novatek_register[1] ? WIRED->novatek_register[1] : NVT_FAST_READ_REGISTER;

	if (!nvt_write_number(restart, NVT_RESET_TO_BOOTLOADER, 1)) {
		return false;
	}
	touch_sleep_ms(5);
	return nvt_write_number(fast, 0, 1);
}

/* how far the firmware has started: at least `state', within that time */
static bool
nvt_wait(uint8_t state, uint32_t ms)
{
	uint64_t until = now_us() + (uint64_t)ms * 1000;
	uint8_t is;
	bool late;

	do {
		late = now_us() >= until;       /* (as in tcm_wait()) */
		touch_sleep_ms(10);
		if (nvt_read(nvt->events + NVT_EVENTS_STATE, &is, 1) && is >= state && is <= NVT_STATE_LAST) {
			return true;
		}
	} while (!late && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST));
	return false;
}

static bool
nvt_start(void)
{
	uint8_t check;

	if (!nvt_to_bootloader()) {
		return false;
	}
	for (unsigned i = 0; i < nvt_parts.count; i++) {
		const struct nvt_part *part = &nvt_parts.part[i];

		if (!nvt_write(part->to, nvt_file + part->from, part->length + 1)) {
			return false;
		}
	}
	/* where the program and its data are, and what they add up to: the chip checks them itself */
	return nvt_write_number(NVT_ILM_ADDRESS, nvt_parts.part[0].to, 3) &&
	       nvt_write_number(NVT_ILM_LENGTH, nvt_parts.part[0].length, nvt->length_bytes) &&
	       nvt_write_number(NVT_ILM_SUM, nvt_parts.sum[0], 4) &&
	       nvt_write_number(NVT_DLM_ADDRESS, nvt_parts.part[1].to, 3) &&
	       nvt_write_number(NVT_DLM_LENGTH, nvt_parts.part[1].length, nvt->length_bytes) &&
	       nvt_write_number(NVT_DLM_SUM, nvt_parts.sum[1], 4) &&
	       nvt_read(NVT_CHECK_ENABLE, &check, 1) && nvt_write_number(NVT_CHECK_ENABLE, check | 0x80u, 1) &&
	       nvt_write_number(nvt->events + NVT_EVENTS_STATE, 0, 1) &&
	       nvt_write_number(nvt->events + NVT_EVENTS_HOST_COMMAND, NVT_COMMAND_CHECK_FIRMWARE, 1) &&
	       nvt_write_number(NVT_BOOT_READY, 1, 1) && nvt_wait(NVT_STATE_STARTED, 300) && nvt_wait(NVT_STATE_RUNNING, 1000);
}

static bool
name_has(const char *name, const char *what)
{
	size_t n = strlen(what);

	for (; *name != 0; name++) {
		if (strncasecmp(name, what, n) == 0) {
			return true;
		}
	}
	return false;
}

/* does a file's name say its chip by the number alone ("nt36672_fw.bin" for an NT36672C)? Another letter is another chip. */
static bool
name_has_number(const char *name, const char *chip)
{
	char number[8];

	strlcpy(number, chip, sizeof(number));                  /* ("NT36672", without the letter) */
	for (; *name != 0; name++) {
		if (strncasecmp(name, number, 7) == 0) {
			char next = (char)(name[7] | 0x20);

			return next < 'a' || next > 'z';
		}
	}
	return false;
}

/*
 * The phone's firmware for the chip: the file the boot-arg touch_fw= names, else the one that can be meant of those the
 * loader read from the vendor partition. A phone has one for each maker of its panel; which is in it a name does not
 * say, and then none is sent, the names are said, and touch_fw= is for the person to set. A file for tests ("mp") is none.
 */
static bool
nvt_find_firmware(void)
{
	struct nvt_firmware parts;
	const uint8_t *data, *found = NULL;
	const char *name, *found_name = "";
	uint64_t size, found_size = 0;
	char asked[64];
	bool several = false;

	/* touch_fw=NAME: the firmware file to send a Novatek, one of those the loader read from the phone (its fw/). */
	if (PE_parse_boot_argn("touch_fw", asked, sizeof(asked)) && asked[0] != 0) {
		const char *problem = "no such file";

		data = darwin_image_file("fw", asked, &size, NULL);
		if (data == NULL || (problem = nvt_firmware_read(data, size, &nvt_parts)) != NULL) {
			printf("touch: Novatek: touch_fw=%s: %s\n", asked, problem);
			return false;
		}
		nvt_file = data;
		return true;
	}
	/* those that name this very chip, then those that give its number without a letter, then those that name none */
	for (unsigned round = 0; round < 3 && found == NULL; round++) {
		for (uint32_t i = 0; (data = darwin_firmware_pack_file(i, &name, &size)) != NULL; i++) {
			if ((!name_has(name, "novatek") && !name_has(name, "nt36")) || name_has(name, "_mp") || name_has(name, "mp_") ||
			    (round == 0 ? !name_has(name, nvt->name) : round == 1 ? !name_has_number(name, nvt->name) : name_has(name, "nt36")) ||
			    nvt_firmware_read(data, size, &parts) != NULL) {
				continue;
			}
			if (found != NULL && (size != found_size || memcmp(data, found, (size_t)size) != 0)) {
				printf("touch: Novatek: %s and %s could both be meant\n", found_name, name);
				several = true;
				continue;
			}
			if (found == NULL) {
				found = data;
				found_name = name;
				found_size = size;
				nvt_parts = parts;
			}
		}
	}
	if (found == NULL || several) {
		printf("touch: Novatek: %s\n", several ? "which is this panel's the boot-arg touch_fw=NAME has to say" :
		    "no firmware for it among the files the loader read from the phone");
		return false;
	}
	printf("touch: Novatek: firmware %s, %llu bytes in %u parts\n", found_name, found_size, nvt_parts.count);
	nvt_file = found;
	return true;
}

static enum found
novatek_probe(void)
{
	uint8_t identity[NVT_IDENTITY_BYTES], info[NVT_INFO_BYTES], version = 0;

	nvt = NULL;
	reset_pulse(1, 10);
	for (unsigned attempt = 0; attempt < 3 && nvt == NULL && nvt_to_bootloader(); attempt++) {
		if (nvt_read(NVT_IDENTITY_FIRST, identity, sizeof(identity)) && (nvt = nvt_chip_of(identity)) == NULL &&
		    nvt_read(NVT_IDENTITY_SECOND, identity, sizeof(identity))) {
			nvt = nvt_chip_of(identity);
		}
	}
	if (nvt == NULL) {
		return NOT_THERE;
	}
	chip_drives_panel = true;
	printf("touch: Novatek %s (%02x %02x %02x %02x %02x %02x)\n", nvt->name, identity[0], identity[1], identity[2], identity[3],
	    identity[4], identity[5]);
	if (nvt_file == NULL && !nvt_find_firmware()) {
		return UNUSABLE;
	}
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (nvt_start() && nvt_read(nvt->events + NVT_EVENTS_INFO, info, sizeof(info)) &&
		    nvt_info(info, &version, &panel_x, &panel_y)) {
			printf("touch: Novatek: firmware version %#x runs\n", version);
			return READY;
		}
	}
	printf("touch: Novatek: the firmware was sent three times and does not start\n");
	return UNUSABLE;
}

static enum looked
novatek_look(struct touch_frame *frame)
{
	uint8_t report[NVT_REPORT_BYTES];

	if (!nvt_read(nvt->events, report, sizeof(report))) {
		return NONSENSE;
	}
	switch (nvt_report(report, panel_x, panel_y, frame)) {
	case NVT_FINGERS:
		return FRAME;
	case NVT_FIRMWARE_GONE:
		return LOST;
	default:
		return NONSENSE;
	}
}

/* ---- which of them it is ----------------------------------------------------------------------------- */

static const struct touch_maker {
	const char *name, *maker, *other_name;  /* (the maker as the loader says it) */
	bool waits;                             /* the interrupt line stays low until the report is read; else it pulses high */
	enum found (*probe)(void);
	enum looked (*look)(struct touch_frame *);
} makers[] = {
	/* (a Synaptics is asked first where nothing says better: asking it writes nothing a stranger would mind) */
	{ "Synaptics", "synaptics", "synaptics", true, synaptics_probe, synaptics_look },
	{ "Novatek", "novatek", "nvt", false, novatek_probe, novatek_look },
};
#define MAKERS                  (sizeof(makers) / sizeof(makers[0]))
static const struct touch_maker *maker;

/* Every maker's controller asked for over the bus as it is set up now, the one the phone's tree names first. */
static enum found
ask_all(void)
{
	char named[24] = "";

	/*
	 * touch_maker=NAME: whom to ask first, synaptics or novatek (nvt); the loader gives it from the phone's device tree.
	 * Both are asked in either case.
	 */
	PE_parse_boot_argn("touch_maker", named, sizeof(named));
	for (unsigned round = 0; round < 2; round++) {
		for (unsigned i = 0; i < MAKERS && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); i++) {
			bool first = strncasecmp(named, makers[i].maker, sizeof(named)) == 0 ||
			    strncasecmp(named, makers[i].other_name, sizeof(named)) == 0;
			enum found found;

			if (first != (round == 0)) {
				continue;
			}
			found = makers[i].probe();
			if (found != NOT_THERE) {
				maker = &makers[i];
				return found;
			}
		}
	}
	return NOT_THERE;
}

static enum found
bring_up(void)
{
	const char *problem;
	enum found found = NOT_THERE;

	if (!touch_power_on()) {
		return NOT_THERE;
	}
	problem = touch_engine_on(spi_hz);
	if (problem != NULL) {
		printf("touch: %s; trying the pins by hand\n", problem);
	} else if ((found = ask_all()) != NOT_THERE) {
		return found;
	}
	spi_transfer = touch_bitbang_transfer;
	touch_bitbang_init();
	found = ask_all();
	if (found == READY) {
		printf("touch: over pins driven by hand\n");
	}
	gpio_set(PIN_CS, true);
	return found;
}

/* ---- its reports ------------------------------------------------------------------------------------- */

static void
post(const struct touch_frame *frame)
{
	for (uint32_t id = 0; id < TOUCH_CONTACTS; id++) {
		uint32_t x, y;

		if (!(frame->active >> id & 1)) {
			if (contact[id].down) {
				darwin_touch_post(DARWIN_TOUCH_UP, id, contact[id].x, contact[id].y);
				contact[id].down = false;
			}
			continue;
		}
		x = (uint32_t)((uint64_t)frame->x[id] * 65535 / panel_x);
		y = (uint32_t)((uint64_t)frame->y[id] * 65535 / panel_y);
		x = flip & 1 ? 65535 - x : x;
		y = flip & 2 ? 65535 - y : y;
		if (!contact[id].down) {
			if (trace && seen.positions < 40) {
				printf("touch: finger %u DOWN at %u,%u\n", id, frame->x[id], frame->y[id]);
			}
			darwin_touch_post(DARWIN_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			darwin_touch_post(DARWIN_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
		seen.positions++;
	}
}

static bool
any_down(void)
{
	bool down = false;

	for (unsigned id = 0; id < TOUCH_CONTACTS; id++) {
		down |= contact[id].down;
	}
	return down;
}

/* The edge the controller announces a report with, kept by the pin until it is taken back (board/tlmm.h). */
static void
latch_on(void)
{
	uint32_t cfg = rd(GPIO_INTR_CFG(PIN_INT)) & ~(INTR_ENABLE | INTR_POLARITY | INTR_DETECTION_MASK);

	wr(GPIO_INTR_CFG(PIN_INT), cfg | INTR_RAW_STATUS_EN | (maker->waits ? INTR_DETECTION(2) | INTR_POLARITY :
	    INTR_DETECTION(1) | INTR_POLARITY));
	wr(GPIO_INTR_STATUS(PIN_INT), 0);
}

static bool
pending(void)
{
	bool latched = (rd(GPIO_INTR_STATUS(PIN_INT)) & 1) != 0;

	if (latched) {
		wr(GPIO_INTR_STATUS(PIN_INT), 0);
	}
	return latched || (maker->waits && !gpio_get(PIN_INT));
}

#define POLL_MS                 8
#define IDLE_POLLS              10              /* (with no finger down and nothing announced: every tenth) */
#define LIFT_US                 250000          /* a finger is lifted when nothing believable was heard for so long */
#define BAD_POLLS_MOST          125             /* after so many in a row the controller is started again ... */
#define RESTARTS_MOST           3               /* ... so many times; forgotten after a minute without trouble */

static struct { unsigned bad, restarts; uint64_t heard, troubled; } trouble;

/* A look at the controller; false: it is given up. */
static bool
poll(unsigned tick)
{
	struct touch_frame frame = { 0 };
	enum looked looked = NOTHING;
	uint64_t now;

	if (!pending() && !any_down() && tick % IDLE_POLLS != 0) {
		return true;
	}
	seen.polls++;
	/* (a Synaptics may have several messages waiting: as long as its line says so) */
	for (unsigned more = 0; more < 4; more++) {
		looked = maker->look(&frame);
		if (looked == FRAME) {
			seen.reports++;
			post(&frame);
		}
		if (looked == NONSENSE || looked == LOST || !maker->waits || gpio_get(PIN_INT)) {
			break;
		}
	}
	now = now_us();
	if (looked == NOTHING || looked == FRAME) {
		trouble.bad = 0;
		trouble.heard = now;
		if (trouble.restarts != 0 && now - trouble.troubled > 60 * 1000000ull) {
			trouble.restarts = 0;
		}
		return true;
	}
	trouble.troubled = now;
	if (seen.bad++ < 4) {
		printf("touch: %s: %s: %02x %02x %02x %02x %02x %02x %02x %02x\n", maker->name, looked == LOST ? "it was reset" :
		    "a report that cannot be", spi_rx[0], spi_rx[1], spi_rx[2], spi_rx[3], spi_rx[4], spi_rx[5], spi_rx[6], spi_rx[7]);
	}
	if (looked == LOST || now - trouble.heard >= LIFT_US) {
		const struct touch_frame none = { 0 };

		post(&none);
	}
	if (looked == LOST || ++trouble.bad >= BAD_POLLS_MOST) {
		if (trouble.restarts++ >= RESTARTS_MOST || maker->probe() != READY) {
			return false;
		}
		latch_on();
		trouble.bad = 0;
		trouble.heard = now_us();
		printf("touch: %s: started again (%u of %u)\n", maker->name, trouble.restarts, RESTARTS_MOST);
	}
	return true;
}

static void
touch_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool mapped = touch_map();
	enum found found;

	if (looking_only) {
		if (mapped) {
			touch_look();
		}
		thread_terminate(current_thread());
		return;
	}
	if (!touch_begin()) {
		thread_terminate(current_thread());
		return;
	}
	found = mapped ? bring_up() : NOT_THERE;
	if (found != READY) {
		touch_power_off();
		touch_done();
		printf("touch: %s\n", found == UNUSABLE ? "the controller is there and cannot be used (above: why)" :
		    "neither a Synaptics nor a Novatek controller answers");
		if (found == NOT_THERE) {
			darwin_touch_absent(DARWIN_HAS_TOUCH_SPI);
		}
		thread_terminate(current_thread());
		return;
	}
	latch_on();
	touch_done();
	printf("touch: %s touch screen ready, %u x %u, ten fingers; looked at every %u ms\n", maker->name, panel_x, panel_y, POLL_MS);
	trouble.heard = now_us();
	for (unsigned tick = 1; touch_begin(); tick++) {
		if (!poll(tick)) {
			const struct touch_frame none = { 0 };

			post(&none);
			printf("touch: %s: given up after repeated errors (%u of %u looks bad)\n", maker->name, seen.bad, seen.polls);
			touch_power_off();
			touch_done();
			break;
		}
		touch_done();
		touch_sleep_ms(POLL_MS);
	}
	/* (or the run's end has the controller: darwin_touch_spi_quiesce() powers it off) */
	thread_terminate(current_thread());
}

void
darwin_touch_spi_init(void)
{
	int32_t enabled = 0;
	thread_t thread;

	/* boot-arg touchscreen=1: the controller started, its touches posted to /dev/darwin-touch; -1: only looked at */
	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	looking_only = enabled == -1;
	if (darwin_board()->pins.tlmm == 0 || darwin_board()->clocks.gcc == 0 || darwin_board()->rpmh.cmd_db == 0) {
		printf("touch: disabled: the SoC file does not say where the pins, the clock controller and RPMh are (pins { }, clocks { }, rpmh { })\n");
		return;
	}
	if (WIRED->serial_engine == 0) {
		printf("touch: disabled: the board file does not say how the controller is wired (touch { })\n");
		return;
	}
	/*
	 * touch_flip=N: bit 0 mirrors the touches left to right, bit 1 top to bottom.
	 * touch_spi_hz=N: the SPI clock, 1 to 10 MHz (9.6 MHz otherwise).
	 * touch_trace=1: the first 40 touches' positions as the controller gives them, in the log.
	 */
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("touch_trace", &trace, sizeof(trace));
	PE_parse_boot_argn("touch_spi_hz", &spi_hz, sizeof(spi_hz));
	if (spi_hz < 1000000 || spi_hz > 10000000) {
		spi_hz = 9600000;
	}
	if (kernel_thread_start(touch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out (osfmk/arm64/loader_return.c): no more polling, the controller powered off. */
void
darwin_touch_spi_quiesce(void)
{
	touch_quiesce();
}
