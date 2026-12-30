/*
 * A touch screen speaking Synaptics TouchComm version 1 over SPI (such as the S3910P on the Xiaomi
 * 14 Pro, shennong, "synaptics,tcm-spi"), as a source of touches for /dev/hakios-touch (sys/board/input.h).
 * Where the chip is, its four SPI pins, reset, attention, supplies and coordinates come from the board's
 * touch-spi { } (board/board.h), on a board that lists "touch-synaptics".
 *
 * Adapted from the shennong 16.5 bring-up driver (shennong_synaptics.c) to HakiOS's board tables, pin/RPMh
 * helpers and clean shutdown (hakios_synaptics_quiesce()):
 *   power    up to two RPMh regulators (for instance "ldob12" at 1.8 V) and an optional analog-enable
 *            GPIO (high = on), each switched only if named by the board
 *   pins     reset (low = in reset), attention (low = message waiting)
 *   SPI      mode 0, MSB first, driven by hand on the board's four bus pins (MISO, MOSI, CLK, CS) so no
 *            GENI serial engine or clocks are touched
 *   chip     TouchComm v1: messages "A5 code length16 payload 5A"; commands "code length16 payload".
 *            After reset the chip sends an identify report; if in boot loader it is told to run its
 *            application. App info gives the coordinate range and touch report config gives the bit layout
 *            (including 1/100 px super-resolution when the field widths carry it).
 *
 * Nothing here is done unless a boot-arg asks for it:
 *   touchscreen=1     powers, resets, identifies and polls the controller
 *   touchscreen=-1    only looks at the pins as left by the firmware and tries one read if not held in reset
 *   touch_flip=N      bit 0 mirrors touches left to right, bit 1 top to bottom (as the other touch drivers)
 *   syna_swap=N       1 swaps X and Y axes
 *   syna_poll_us=N    attention polling interval in microseconds (250 to 100000; default 4000)
 *   syna_gap_us=N     gap before asserting chip select in microseconds (0 to 20000; default 200)
 *   syna_iovdd=0      leaves io-supply alone instead of asking RPMh for 1.8 V (default 1)
 *   syna_keep=1       keeps reports that arrive more than 30 times a second instead of DISABLE_REPORT
 *   syna_dump=N       prints the first N TouchComm messages in hex
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

#define say hakios_say

static vm_offset_t tlmm, rsc, cmd_db;

#define HAKIOS_TLMM tlmm
#include "tlmm.h"

#define TLMM_PHYS               (hakios_board()->pins.tlmm)
#define WIRED                   (&hakios_board()->touch_spi)
#define PIN_MISO                ((unsigned)WIRED->miso)
#define PIN_MOSI                ((unsigned)WIRED->mosi)
#define PIN_CLK                 ((unsigned)WIRED->clock)
#define PIN_CS                  ((unsigned)WIRED->chip_select)
#define PIN_RESET               ((unsigned)WIRED->reset)
#define PIN_ATTN                ((unsigned)WIRED->interrupt)
#define PIN_AVDD                ((unsigned)WIRED->analog_enable)
#define HAS_AVDD                (WIRED->analog_enable >= 0)

static bool looking_only;               /* touchscreen=-1 */
static bool leaving;                    /* hakios_synaptics_quiesce(): stop polling, restore pins/supplies */
static bool busy;                       /* true while the thread touches the chip or SPI pins */
static bool avdd_on;

/* Saved pin state as found before first touch, restored at shutdown. */
enum { SAVED_MISO = 0, SAVED_MOSI, SAVED_CLK, SAVED_CS, SAVED_RESET, SAVED_ATTN, SAVED_AVDD, SAVED_COUNT };
static uint32_t saved_cfg[SAVED_COUNT], saved_io[SAVED_COUNT];
static bool pins_recorded, spi_pins_taken, all_pins_taken;

static void
show_pin(unsigned pin, const char *what)
{
	uint32_t cfg = rd(GPIO_CFG(pin)), io = rd(GPIO_IO(pin));

	say("syna: gpio%u (%s): function %u, pull %u, %u mA, %s, reads %u\n", pin, what, (cfg >> 2) & 15, cfg & 3,
	    (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "drives high" : "drives low") : "input", io & 1);
}

static void
show_pins(const char *when)
{
	say("syna: %s:\n", when);
	show_pin(PIN_MISO, "SPI MISO");
	show_pin(PIN_MOSI, "SPI MOSI");
	show_pin(PIN_CLK, "SPI CLK");
	show_pin(PIN_CS, "SPI CS");
	show_pin(PIN_RESET, "reset");
	show_pin(PIN_ATTN, "attention");
	if (HAS_AVDD) {
		show_pin(PIN_AVDD, "analog supply's switch");
	}
}

static void
record_one(unsigned slot, unsigned pin)
{
	saved_cfg[slot] = rd(GPIO_CFG(pin));
	saved_io[slot] = rd(GPIO_IO(pin));
}

static void
restore_one(unsigned slot, unsigned pin)
{
	wr(GPIO_IO(pin), saved_io[slot] & 2);
	wr(GPIO_CFG(pin), saved_cfg[slot]);
}

static void
pins_record(void)
{
	if (pins_recorded) {
		return;
	}
	record_one(SAVED_MISO, PIN_MISO);
	record_one(SAVED_MOSI, PIN_MOSI);
	record_one(SAVED_CLK, PIN_CLK);
	record_one(SAVED_CS, PIN_CS);
	record_one(SAVED_RESET, PIN_RESET);
	record_one(SAVED_ATTN, PIN_ATTN);
	if (HAS_AVDD) {
		record_one(SAVED_AVDD, PIN_AVDD);
	}
	__atomic_store_n(&pins_recorded, true, __ATOMIC_SEQ_CST);
}

static void
pins_restore(void)
{
	if (!__atomic_load_n(&pins_recorded, __ATOMIC_SEQ_CST)) {
		return;
	}
	if (__atomic_load_n(&all_pins_taken, __ATOMIC_SEQ_CST)) {
		restore_one(SAVED_RESET, PIN_RESET);
		restore_one(SAVED_ATTN, PIN_ATTN);
		if (HAS_AVDD) {
			restore_one(SAVED_AVDD, PIN_AVDD);
		}
		__atomic_store_n(&all_pins_taken, false, __ATOMIC_SEQ_CST);
	}
	if (__atomic_load_n(&spi_pins_taken, __ATOMIC_SEQ_CST)) {
		restore_one(SAVED_MISO, PIN_MISO);
		restore_one(SAVED_MOSI, PIN_MOSI);
		restore_one(SAVED_CLK, PIN_CLK);
		restore_one(SAVED_CS, PIN_CS);
		__atomic_store_n(&spi_pins_taken, false, __ATOMIC_SEQ_CST);
	}
}

/* ---- supplies (RPMh) ----------------------------------------------------------------------------- */

#define CMD_DB_PHYS             (hakios_board()->rpmh.cmd_db)
#define CMD_DB_SIZE             (hakios_board()->rpmh.cmd_db_size)
#define RSC_PHYS                (hakios_board()->rpmh.rsc)
#define RSC_SIZE                0x10000UL
#include "rpmh.h"
#include "cmd_db.h"

#define VRM_VOLTAGE             0
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

static uint32_t io_supply_at, analog_supply_at;

static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;

	if (db == NULL || rsc == 0) {
		say("syna: RPMh or its command database is not mapped\n");
		return 0;
	}
	if (!hakios_cmd_db_valid(db)) {
		say("syna: no command database (magic %02x %02x %02x %02x)\n", db->magic[0], db->magic[1], db->magic[2],
		    db->magic[3]);
		return 0;
	}
	return hakios_cmd_db_address(db, CMD_DB_SIZE, name);
}

static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	bool locking = !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST);
	const char *problem;

	if (locking) {
		hakios_rpmh_lock();
	}
	problem = hakios_rpmh_send_rsc(rsc, hakios_board()->rpmh.tcs_offset, address, data, count);
	if (locking) {
		hakios_rpmh_unlock();
	}
	if (problem != NULL) {
		say("syna: RPMh: %s\n", problem);
	}
	return problem == NULL;
}

static bool
supply_on(const char *name, uint32_t millivolts, uint32_t *asked)
{
	uint32_t base = rpmh_address(name);
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { millivolts, 1, VRM_MODE_LDO_HPM };

	if (base == 0 || (base >> 16 & 0xf) != 4) {
		say("syna: RPMh: no regulator \"%s\" (address %#x)\n", name, base);
		return false;
	}
	say("syna: RPMh regulator %s at %#x (%u mV)\n", name, base, millivolts);
	*asked = base;
	return rpmh_write(address, data, 3);
}

static void
supply_off(const char *name, uint32_t *asked)
{
	uint32_t base = *asked;
	uint32_t address = base + VRM_ENABLE, off = 0;

	if (base == 0) {
		return;
	}
	*asked = 0;
	(void)rpmh_write(&address, &off, 1);
	say("syna: regulator %s: vote withdrawn\n", name);
}

/* ---- SPI by hand: mode 0, MSB first, chip select low for the whole of one transfer ---------------- */

static uint32_t gap_us = 200;           /* boot-arg syna_gap_us */

static void
spi_init(void)
{
	__atomic_store_n(&spi_pins_taken, true, __ATOMIC_SEQ_CST);
	gpio_output(PIN_CS, true, PULL_NONE, 6);
	gpio_output(PIN_CLK, false, PULL_NONE, 6);
	gpio_output(PIN_MOSI, false, PULL_NONE, 6);
	gpio_configure(PIN_MISO, 0, PULL_DOWN, 2, false);       /* bias-pull-down */
}

static void
spi_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	if (gap_us > 0) {
		sleep_us(gap_us);
	}
	gpio_set(PIN_CS, false);
	for (int i = 0; i < 8; i++) {
		(void)gpio_get(PIN_CS);
	}
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0xff, in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			gpio_set(PIN_MOSI, (out >> bit) & 1);
			(void)gpio_get(PIN_MOSI);
			gpio_set(PIN_CLK, true);
			in = (uint8_t)(in << 1 | gpio_get(PIN_MISO));
			gpio_set(PIN_CLK, false);
		}
		if (rx) {
			rx[i] = in;
		}
	}
	gpio_set(PIN_CS, true);
}

/* ---- TouchComm v1 -------------------------------------------------------------------------------- */

#define MESSAGE_MARKER          0xa5
#define MESSAGE_PADDING         0x5a

#define CMD_IDENTIFY            0x02
#define CMD_RESET               0x04
#define CMD_ENABLE_REPORT       0x05
#define CMD_DISABLE_REPORT      0x06
#define CMD_GET_BOOT_INFO       0x10
#define CMD_RUN_APPLICATION     0x14
#define CMD_GET_APP_INFO        0x20
#define CMD_GET_TOUCH_REPORT_CONFIG 0x25

#define STATUS_IDLE             0x00
#define STATUS_OK               0x01
#define STATUS_BUSY             0x02
#define STATUS_CONTINUED_READ   0x03
#define STATUS_ERROR            0x0f
#define STATUS_INVALID          0xff

#define REPORT_IDENTIFY         0x10
#define REPORT_TOUCH            0x11
#define REPORT_STATUS           0x1b
#define REPORT_PRINTF           0x82

#define MODE_APPLICATION        0x01
#define MODE_HOST_DOWNLOAD      0x02
#define MODE_BOOTLOADER         0x0b
#define MODE_TDDI_BOOTLOADER    0x0c

#define MAX_PAYLOAD             2048
#define CHUNK                   256

static uint8_t message[4 + MAX_PAYLOAD + 1];
static uint8_t chunk[2 + CHUNK];
static uint32_t dump;                   /* boot-arg syna_dump */

static struct {
	uint32_t looks, messages, touch_reports, touches, bad, other, resets;
	uint32_t last_x, last_y;
} seen;

static void
hex_line(const char *what, const uint8_t *data, uint32_t length)
{
	char line[3 * 48 + 8];
	uint32_t n = length < 48 ? length : 48, at = 0;

	for (uint32_t i = 0; i < n; i++) {
		at += (uint32_t)snprintf(line + at, sizeof(line) - at, "%02x ", data[i]);
	}
	say("syna: %s (%u bytes): %s%s\n", what, length, line, length > n ? "..." : "");
}

#define MIN_READ_LENGTH         9
#define MAX_PREDICTED           160

static uint32_t read_length = MIN_READ_LENGTH;
static bool lost;

static void
drain(void)
{
	for (int i = 0; i < 16; i++) {
		bool ended = true;

		if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			return;
		}
		spi_transfer(NULL, chunk, sizeof(chunk));
		if (chunk[0] != MESSAGE_MARKER || chunk[1] != STATUS_CONTINUED_READ) {
			return;
		}
		for (uint32_t j = sizeof(chunk) - 8; j < sizeof(chunk); j++) {
			ended &= chunk[j] == MESSAGE_PADDING;
		}
		if (ended) {
			return;
		}
	}
	say("syna: a message that does not end\n");
	lost = true;
}

static bool
read_message(uint8_t *code, uint32_t *length)
{
	uint32_t first = read_length, total, at;

	spi_transfer(NULL, message, first);
	if (message[0] != MESSAGE_MARKER) {
		return false;
	}
	*code = message[1];
	*length = message[2] | (uint32_t)message[3] << 8;
	if (*code == STATUS_CONTINUED_READ) {
		if (seen.bad++ < 8) {
			say("syna: out of step: the rest of an earlier message where a new one should begin; reading it away\n");
		}
		drain();
		*length = 0;
		return false;
	}
	if (*code == STATUS_IDLE || *code == STATUS_BUSY) {
		*length = 0;
		return true;
	}
	if (*code == STATUS_INVALID) {
		return false;
	}
	if (*length > 4096) {
		if (seen.bad++ < 8) {
			say("syna: implausible message %#x length %u\n", *code, *length);
		}
		drain();
		return false;
	}
	total = 4 + *length + 1;
	at = first;
	while (at < total) {
		uint32_t n = total - at > CHUNK ? CHUNK : total - at;

		if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			return false;
		}
		if (n == 1) {
			if (at < sizeof(message)) {
				message[at] = MESSAGE_PADDING;
			}
			at++;
			continue;
		}
		spi_transfer(NULL, chunk, 2 + n);
		if (chunk[0] != MESSAGE_MARKER || chunk[1] != STATUS_CONTINUED_READ) {
			if (seen.bad++ < 8) {
				say("syna: continued read of %#x (%u bytes, at %u) began %02x %02x, not a5 03\n", *code, *length, at,
				    chunk[0], chunk[1]);
			}
			return false;
		}
		for (uint32_t i = 0; i < n; i++) {
			if (at + i < sizeof(message)) {
				message[at + i] = chunk[2 + i];
			}
		}
		at += n;
	}
	if (*length > MAX_PAYLOAD) {
		say("syna: message %#x of %u bytes, only the first %u kept\n", *code, *length, MAX_PAYLOAD);
		*length = MAX_PAYLOAD;
	} else if (message[4 + *length] != MESSAGE_PADDING) {
		if (seen.bad++ < 8) {
			say("syna: message %#x (%u bytes) ends in %02x, not 5a\n", *code, *length, message[4 + *length]);
		}
		return false;
	}
	read_length = total < MIN_READ_LENGTH ? MIN_READ_LENGTH : total > MAX_PREDICTED ? MAX_PREDICTED : total;
	if (dump) {
		dump--;
		char what[24];
		snprintf(what, sizeof(what), "message %#x", *code);
		hex_line(what, message + 4, *length);
	}
	return true;
}

static void
write_command(uint8_t cmd, const uint8_t *payload, uint16_t length)
{
	uint8_t out[3 + 64];

	if (length > sizeof(out) - 3) {
		return;
	}
	out[0] = cmd;
	out[1] = (uint8_t)length;
	out[2] = (uint8_t)(length >> 8);
	for (uint16_t i = 0; i < length; i++) {
		out[3 + i] = payload[i];
	}
	spi_transfer(out, NULL, 3 + length);
}

/* ---- chip identification and report handling ----------------------------------------------------- */

static struct {
	bool known;
	uint8_t version, mode;
	char part[17];
	uint32_t build, max_write;
} id;
static uint32_t max_x = 1439, max_y = 3199, max_objects = 10;
static uint8_t report_config[256];
static uint32_t report_config_length;

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t
le32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static const char *
mode_name(uint8_t mode)
{
	switch (mode) {
	case MODE_APPLICATION: return "application";
	case MODE_HOST_DOWNLOAD: return "waiting for its firmware from the host";
	case MODE_BOOTLOADER: return "boot loader";
	case MODE_TDDI_BOOTLOADER: return "TDDI boot loader";
	case 0x0e: return "production test";
	default: return "unknown";
	}
}

static void
take_identify(const uint8_t *p, uint32_t length)
{
	uint8_t raw[24] = { 0 };

	for (uint32_t i = 0; i < length && i < sizeof(raw); i++) {
		raw[i] = p[i];
	}
	id.known = true;
	id.version = raw[0];
	id.mode = raw[1];
	for (int i = 0; i < 16; i++) {
		id.part[i] = raw[2 + i] >= 0x20 && raw[2 + i] < 0x7f ? (char)raw[2 + i] : (raw[2 + i] ? '?' : 0);
	}
	id.part[16] = 0;
	id.build = le32(raw + 18);
	id.max_write = le16(raw + 22);
	say("syna: identify: TouchComm %u, mode %#x (%s), part \"%s\", build %u, writes up to %u bytes\n", id.version,
	    id.mode, mode_name(id.mode), id.part, id.build, id.max_write);
}

static void parse_touch_report(const uint8_t *report, uint32_t length);
static bool reconfigure;
static bool turned_off[256];
static uint32_t per_second[256];

static void
take_report(uint8_t code, const uint8_t *payload, uint32_t length)
{
	static uint8_t shown_other[256];

	switch (code) {
	case REPORT_IDENTIFY:
		take_identify(payload, length);
		seen.resets++;
		reconfigure = true;
		break;
	case REPORT_TOUCH:
		seen.touch_reports++;
		parse_touch_report(payload, length);
		break;
	case REPORT_PRINTF: {
		char text[120];
		uint32_t n = length < sizeof(text) - 1 ? length : sizeof(text) - 1;

		for (uint32_t i = 0; i < n; i++) {
			text[i] = payload[i] >= 0x20 && payload[i] < 0x7f ? (char)payload[i] : ' ';
		}
		text[n] = 0;
		say("syna: the chip prints: %s\n", text);
		break;
	}
	default:
		seen.other++;
		if (shown_other[code] < 3) {
			shown_other[code]++;
			char what[32];
			snprintf(what, sizeof(what), "report %#x", code);
			hex_line(what, payload, length);
		}
		break;
	}
}

static bool
wait_message(uint32_t ms, uint8_t *code, uint32_t *length)
{
	for (uint32_t t = 0; t < ms * 2; t++) {
		if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			return false;
		}
		if (!gpio_get(PIN_ATTN) || t % 40 == 39) {
			if (read_message(code, length) && *code != STATUS_IDLE && *code != STATUS_BUSY &&
			    *code != STATUS_CONTINUED_READ) {
				return true;
			}
		}
		sleep_us(500);
	}
	return false;
}

static bool
command_with(uint8_t cmd, const uint8_t *payload, uint16_t payload_length, uint32_t *length, uint32_t ms)
{
	uint8_t code;

	write_command(cmd, payload, payload_length);
	for (uint64_t start = now_us(); now_us() - start < (uint64_t)ms * 1000;) {
		if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) || !wait_message(ms, &code, length)) {
			break;
		}
		if (code == STATUS_OK) {
			return true;
		}
		if (code >= 0x0b && code <= STATUS_ERROR) {
			say("syna: command %#x: error %#x%s\n", cmd, code, *length ? "," : "");
			if (*length) {
				hex_line("error payload", message + 4, *length);
			}
			return false;
		}
		if (code >= REPORT_IDENTIFY) {
			take_report(code, message + 4, *length);
			if (code == REPORT_IDENTIFY && (cmd == CMD_RESET || cmd == CMD_RUN_APPLICATION)) {
				return true;
			}
		}
	}
	if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		say("syna: command %#x: no answer in %u ms\n", cmd, ms);
	}
	return false;
}

static bool
command(uint8_t cmd, uint32_t *length, uint32_t ms)
{
	return command_with(cmd, NULL, 0, length, ms);
}

/* ---- Touch report parsing ------------------------------------------------------------------------ */

#define TOUCH_END                       0x00
#define TOUCH_FOREACH_ACTIVE_OBJECT     0x01
#define TOUCH_FOREACH_OBJECT            0x02
#define TOUCH_FOREACH_END               0x03
#define TOUCH_PAD_TO_NEXT_BYTE          0x04
#define TOUCH_OBJECT_N_INDEX            0x06
#define TOUCH_OBJECT_N_CLASSIFICATION   0x07
#define TOUCH_OBJECT_N_X_POSITION       0x08
#define TOUCH_OBJECT_N_Y_POSITION       0x09
#define TOUCH_NUM_OF_ACTIVE_OBJECTS     0x18

#define CLASS_FINGER                    1
#define CLASS_GLOVED_FINGER             2

#define MAX_FINGERS                     10

static uint32_t
bits_at(const uint8_t *report, uint32_t length, uint32_t offset, uint32_t bits)
{
	uint32_t value = 0;

	if (bits == 0 || bits > 32 || offset + bits > length * 8) {
		return 0;
	}
	for (uint32_t i = 0; i < bits; i++) {
		uint32_t at = offset + i;

		value |= (uint32_t)((report[at / 8] >> (at % 8)) & 1) << i;
	}
	return value;
}

static uint32_t
loop_bits(uint32_t from, uint32_t *end)
{
	uint32_t bits = 0, i = from;

	while (i < report_config_length) {
		uint8_t code = report_config[i++];

		if (code == TOUCH_FOREACH_END || code == TOUCH_END) {
			break;
		}
		if (code == TOUCH_PAD_TO_NEXT_BYTE || code == TOUCH_FOREACH_ACTIVE_OBJECT || code == TOUCH_FOREACH_OBJECT) {
			continue;
		}
		if (i < report_config_length) {
			bits += report_config[i++];
		}
	}
	*end = i;
	return bits;
}

static struct {
	bool down, seen;
	uint32_t x, y;
} contact[MAX_FINGERS];
static uint32_t flip, swap_axes;
static uint32_t super_x = 1, super_y = 1;

static void
post_finger(uint32_t finger, uint32_t raw_x, uint32_t raw_y)
{
	static unsigned shown;
	uint32_t x, y, span_x, span_y;

	if (raw_x > max_x + 1 && super_x == 1 && raw_x <= (max_x + 1) * 100) {
		super_x = 100;
		say("syna: x positions are in 1/100 pixel\n");
	}
	if (raw_y > max_y + 1 && super_y == 1 && raw_y <= (max_y + 1) * 100) {
		super_y = 100;
		say("syna: y positions are in 1/100 pixel\n");
	}
	span_x = (max_x + 1) * super_x - 1;
	span_y = (max_y + 1) * super_y - 1;
	if (shown < 20) {
		shown++;
		say("syna: finger %u at %u, %u (of %u x %u)\n", finger, raw_x, raw_y, span_x, span_y);
	}
	seen.touches++;
	seen.last_x = raw_x;
	seen.last_y = raw_y;
	x = raw_x >= span_x ? 65535 : (uint32_t)((uint64_t)raw_x * 65535 / span_x);
	y = raw_y >= span_y ? 65535 : (uint32_t)((uint64_t)raw_y * 65535 / span_y);
	if (swap_axes) {
		uint32_t t = x;

		x = y;
		y = t;
	}
	if (flip & 1) {
		x = 65535 - x;
	}
	if (flip & 2) {
		y = 65535 - y;
	}
	contact[finger].seen = true;
	if (!contact[finger].down) {
		hakios_touch_post(HAKIOS_TOUCH_DOWN, finger, x, y);
	} else if (contact[finger].x != x || contact[finger].y != y) {
		hakios_touch_post(HAKIOS_TOUCH_MOVE, finger, x, y);
	}
	contact[finger].down = true;
	contact[finger].x = x;
	contact[finger].y = y;
}

static void
release_fingers(void)
{
	for (uint32_t i = 0; i < MAX_FINGERS; i++) {
		if (contact[i].down) {
			contact[i].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, contact[i].x, contact[i].y);
		}
	}
}

static void
parse_touch_report(const uint8_t *report, uint32_t length)
{
	static unsigned unknown_shown, class_shown;
	uint32_t idx = 0, offset = 0, active = (uint32_t)-1;
	uint32_t loop_start = 0, loop_end = 0, per_object = 0, pass = 0;
	bool in_loop = false, active_only = false;
	struct { uint32_t index, cls, x, y; } object = { 0, 0, 0, 0 };

	if (report_config_length == 0) {
		return;
	}
	for (int i = 0; i < MAX_FINGERS; i++) {
		contact[i].seen = false;
	}
	while (idx < report_config_length) {
		uint8_t code = report_config[idx++];
		uint32_t bits, value;

		switch (code) {
		case TOUCH_END:
			idx = report_config_length;
			break;
		case TOUCH_FOREACH_ACTIVE_OBJECT:
		case TOUCH_FOREACH_OBJECT:
			active_only = code == TOUCH_FOREACH_ACTIVE_OBJECT;
			per_object = loop_bits(idx, &loop_end);
			loop_start = idx;
			pass = 0;
			if (active_only && (active == 0 || (active == (uint32_t)-1 && offset + per_object > length * 8))) {
				idx = loop_end;
				break;
			}
			in_loop = true;
			object.index = 0;
			object.cls = object.x = object.y = 0;
			break;
		case TOUCH_FOREACH_END:
			if (!in_loop) {
				break;
			}
			if (object.cls == CLASS_FINGER || object.cls == CLASS_GLOVED_FINGER) {
				if (object.index < MAX_FINGERS) {
					post_finger(object.index, object.x, object.y);
				}
			} else if (object.cls != 0 && class_shown++ < 8) {
				say("syna: object %u of class %u at %u, %u (not a finger: left out)\n", object.index, object.cls,
				    object.x, object.y);
			}
			pass++;
			if (active_only ? (active != (uint32_t)-1 ? pass < active : offset + per_object <= length * 8)
			    : pass < max_objects) {
				if (pass < 32) {
					idx = loop_start;
					object.index = pass;
					object.cls = object.x = object.y = 0;
					break;
				}
			}
			in_loop = false;
			break;
		case TOUCH_PAD_TO_NEXT_BYTE:
			offset = (offset + 7) & ~7u;
			break;
		default:
			if (idx >= report_config_length) {
				break;
			}
			bits = report_config[idx++];
			value = bits_at(report, length, offset, bits);
			offset += bits;
			switch (code) {
			case TOUCH_OBJECT_N_INDEX: object.index = value; break;
			case TOUCH_OBJECT_N_CLASSIFICATION: object.cls = value; break;
			case TOUCH_OBJECT_N_X_POSITION: object.x = value; break;
			case TOUCH_OBJECT_N_Y_POSITION: object.y = value; break;
			case TOUCH_NUM_OF_ACTIVE_OBJECTS: active = value; break;
			default:
				if (code > TOUCH_NUM_OF_ACTIVE_OBJECTS + 1 && unknown_shown++ < 4) {
					say("syna: report field %#x (%u bits) skipped\n", code, bits);
				}
				break;
			}
			break;
		}
	}
	for (uint32_t i = 0; i < MAX_FINGERS; i++) {
		if (contact[i].down && !contact[i].seen) {
			contact[i].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, i, contact[i].x, contact[i].y);
		}
	}
}

/* ---- power up/down and configuration ------------------------------------------------------------- */

static void
power_on(bool iovdd)
{
	pins_record();
	__atomic_store_n(&all_pins_taken, true, __ATOMIC_SEQ_CST);
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	gpio_configure(PIN_ATTN, 0, PULL_NONE, 2, false);
	spi_init();
	if (iovdd && WIRED->io_supply != NULL) {
		(void)supply_on(WIRED->io_supply, 1800, &io_supply_at);
	}
	if (WIRED->analog_supply != NULL) {
		(void)supply_on(WIRED->analog_supply, 3000, &analog_supply_at);
	}
	sleep_ms(3);
	if (HAS_AVDD) {
		gpio_output(PIN_AVDD, true, PULL_NONE, 2);
		__atomic_store_n(&avdd_on, true, __ATOMIC_SEQ_CST);
	}
	sleep_ms(50);
	gpio_set(PIN_RESET, true);
	sleep_ms(200);
}

static void
power_off(void)
{
	if (__atomic_load_n(&all_pins_taken, __ATOMIC_SEQ_CST)) {
		gpio_set(PIN_RESET, false);
		spin_us(2000);
		if (__atomic_load_n(&avdd_on, __ATOMIC_SEQ_CST)) {
			gpio_set(PIN_AVDD, false);
			__atomic_store_n(&avdd_on, false, __ATOMIC_SEQ_CST);
		}
	}
	if (WIRED->analog_supply != NULL) {
		supply_off(WIRED->analog_supply, &analog_supply_at);
	}
	if (WIRED->io_supply != NULL) {
		supply_off(WIRED->io_supply, &io_supply_at);
	}
	pins_restore();
}

static void
hard_reset(void)
{
	gpio_set(PIN_RESET, false);
	sleep_ms(10);
	gpio_set(PIN_RESET, true);
	sleep_ms(200);
}

static bool
find_chip(void)
{
	uint8_t code;
	uint32_t length;

	id.known = false;
	for (int i = 0; i < 3 && !id.known && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); i++) {
		if (wait_message(i == 0 ? 300 : 100, &code, &length)) {
			if (code == REPORT_IDENTIFY) {
				take_identify(message + 4, length);
			} else if (code >= REPORT_IDENTIFY) {
				take_report(code, message + 4, length);
			}
		}
	}
	if (!id.known && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && command(CMD_IDENTIFY, &length, 200)) {
		take_identify(message + 4, length);
	}
	if (!id.known && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		uint8_t raw[8];

		spi_transfer(NULL, raw, sizeof(raw));
		say("syna: no answer; a read gives %02x %02x %02x %02x %02x %02x %02x %02x (attention line %s)\n",
		    raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7], gpio_get(PIN_ATTN) ? "high" : "low");
	}
	return id.known;
}

static bool
configure(void)
{
	uint32_t length;

	reconfigure = false;
	if (id.mode == MODE_BOOTLOADER || id.mode == MODE_TDDI_BOOTLOADER) {
		if (command(CMD_GET_BOOT_INFO, &length, 200) && length >= 2) {
			say("syna: boot loader: status %#x%s\n", message[5],
			    message[5] == 0xfe ? " (bad application firmware)" : "");
		}
		say("syna: telling the chip to run its application\n");
		if (!command(CMD_RUN_APPLICATION, &length, 1000)) {
			return false;
		}
	}
	if (id.mode == MODE_HOST_DOWNLOAD) {
		say("syna: the chip has no firmware of its own and waits for it from the host\n");
		return false;
	}
	if (id.mode != MODE_APPLICATION) {
		say("syna: the chip is in mode %#x (%s), not running its application\n", id.mode, mode_name(id.mode));
		return false;
	}
	for (int i = 0; i < 20; i++) {
		if (!command(CMD_GET_APP_INFO, &length, 200) || length < 4) {
			return false;
		}
		if (le16(message + 4 + 2) != 0x01) {
			break;
		}
		sleep_ms(50);
	}
	{
		const uint8_t *a = message + 4;
		char config_id[17];

		for (int i = 0; i < 16; i++) {
			config_id[i] = length >= 32 && a[16 + i] >= 0x20 && a[16 + i] < 0x7f ? (char)a[16 + i] : '.';
		}
		config_id[16] = 0;
		say("syna: application %u, status %u; config %s; touch report config up to %u bytes, report up to %u\n",
		    le16(a), le16(a + 2), config_id, length >= 14 ? le16(a + 12) : 0, length >= 16 ? le16(a + 14) : 0);
		if (length >= 38) {
			max_x = le16(a + 32);
			max_y = le16(a + 34);
			max_objects = le16(a + 36);
			say("syna: %u x %u, up to %u objects; sensor image %u x %u\n", max_x, max_y, max_objects,
			    length >= 44 ? le16(a + 42) : 0, length >= 42 ? le16(a + 40) : 0);
		}
		if (max_x == 0 || max_y == 0) {
			max_x = WIRED->max_x ? WIRED->max_x - 1 : 1439;
			max_y = WIRED->max_y ? WIRED->max_y - 1 : 3199;
		}
		if (max_objects == 0 || max_objects > 32) {
			max_objects = MAX_FINGERS;
		}
	}
	if (!command(CMD_GET_TOUCH_REPORT_CONFIG, &length, 200) || length == 0) {
		say("syna: no touch report configuration\n");
		return false;
	}
	report_config_length = length < sizeof(report_config) ? length : sizeof(report_config);
	for (uint32_t i = 0; i < report_config_length; i++) {
		report_config[i] = message[4 + i];
	}
	hex_line("touch report config", report_config, report_config_length);
	super_x = super_y = 1;
	for (uint32_t i = 0; i + 1 < report_config_length; i++) {
		uint8_t code = report_config[i];

		if (code == TOUCH_END || code == TOUCH_FOREACH_ACTIVE_OBJECT || code == TOUCH_FOREACH_OBJECT ||
		    code == TOUCH_FOREACH_END || code == TOUCH_PAD_TO_NEXT_BYTE) {
			continue;
		}
		if (code == TOUCH_OBJECT_N_X_POSITION && report_config[i + 1] < 32 &&
		    (1u << report_config[i + 1]) > (max_x + 1) * 50) {
			super_x = 100;
		}
		if (code == TOUCH_OBJECT_N_Y_POSITION && report_config[i + 1] < 32 &&
		    (1u << report_config[i + 1]) > (max_y + 1) * 50) {
			super_y = 100;
		}
		i++;
	}
	if (super_x > 1 || super_y > 1) {
		say("syna: positions in 1/100 pixel (x %s, y %s), by the widths of their fields\n", super_x > 1 ? "yes" : "no",
		    super_y > 1 ? "yes" : "no");
	}
	{
		uint8_t report = REPORT_TOUCH;
		uint32_t n;

		say("syna: ENABLE_REPORT %#x: %s\n", report, command_with(CMD_ENABLE_REPORT, &report, 1, &n, 200) ? "ok" : "refused");
	}
	for (int i = 0; i < 256; i++) {
		turned_off[i] = false;
	}
	reconfigure = false;
	return true;
}

static bool
bring_up(void)
{
	uint32_t iovdd = 1;

	PE_parse_boot_argn("syna_iovdd", &iovdd, sizeof(iovdd));
	show_pins("as found");
	power_on(iovdd != 0);
	show_pins("powered");
	for (int attempt = 0; attempt < 2 && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); attempt++) {
		if (attempt) {
			say("syna: resetting the chip once more\n");
			hard_reset();
		}
		if (find_chip()) {
			return configure();
		}
	}
	show_pins("no answer");
	return false;
}

static void
syna_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t poll_us = 4000, idle = 0, idle_looks, keep = 0;
	uint32_t bad_streak = 0, resets_left = 3;

	PE_parse_boot_argn("syna_poll_us", &poll_us, sizeof(poll_us));
	if (poll_us < 250 || poll_us > 100000) {
		poll_us = 4000;
	}
	idle_looks = 80000 / poll_us;

	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (WIRED->io_supply != NULL || WIRED->analog_supply != NULL) {
		rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
		cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
	}

	if (looking_only) {
		__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
		say("syna: touchscreen=-1: looking only\n");
		show_pins("as found");
		uint32_t rcfg = rd(GPIO_CFG(PIN_RESET)), rio = rd(GPIO_IO(PIN_RESET));
		bool reset_high = (rcfg & CFG_OUTPUT) ? (rio & 2) != 0 : (rio & 1) != 0;
		if (reset_high) {
			pins_record();
			spi_init();
			(void)find_chip();
			pins_restore();
		} else {
			say("syna: reset is held low: chip not queried\n");
		}
		__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		say("syna: touchscreen=-1: nothing powered, configured or written\n");
		thread_terminate(current_thread());
		return;
	}

	__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
	if (!bring_up()) {
		power_off();
		__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		say("syna: no Synaptics touch screen (touchscreen unavailable)\n");
		thread_terminate(current_thread());
		return;
	}
	__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);

	say("syna: touch screen ready, %u x %u (up to %u fingers, 1/%u x 1/%u px); the attention line (gpio%u) is looked at every %u us\n",
	    max_x + 1, max_y + 1, max_objects, super_x, super_y, PIN_ATTN, poll_us);
	PE_parse_boot_argn("syna_keep", &keep, sizeof(keep));

	for (uint64_t second = now_us(), status = second; !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST);) {
		uint8_t code;
		uint32_t length;
		uint64_t now;

		seen.looks++;
		if (!gpio_get(PIN_ATTN) || ++idle >= idle_looks) {
			idle = 0;
			__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
			if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && read_message(&code, &length)) {
				bad_streak = 0;
				if (code >= REPORT_IDENTIFY) {
					seen.messages++;
					per_second[code]++;
					take_report(code, message + 4, length);
				}
			} else if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
				seen.bad++;
				if (++bad_streak >= 125) {
					bad_streak = 0;
					lost = true;
				}
			}
			__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		}
		if (lost && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			lost = false;
			release_fingers();
			if (resets_left == 0) {
				__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
				power_off();
				__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
				say("syna: stopped: the chip does not come back (touchscreen unavailable)\n");
				thread_terminate(current_thread());
				return;
			}
			resets_left--;
			say("syna: resetting the chip to get back in step\n");
			__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
			hard_reset();
			if (!find_chip()) {
				power_off();
				__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
				say("syna: stopped: the chip does not come back (touchscreen unavailable)\n");
				thread_terminate(current_thread());
				return;
			}
			__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
			reconfigure = true;
		}
		if (reconfigure && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			say("syna: the chip has reset; asking it again how it reports\n");
			release_fingers();
			__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
			if (!configure()) {
				power_off();
				__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
				say("syna: stopped: the chip does not come back (touchscreen unavailable)\n");
				thread_terminate(current_thread());
				return;
			}
			__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		}
		now = now_us();
		if (now - second >= 1000000) {
			second = now;
			for (uint32_t c = REPORT_IDENTIFY; c < 256; c++) {
				if (per_second[c] > 30 && c != REPORT_TOUCH && c != REPORT_IDENTIFY && !turned_off[c] && !keep) {
					uint8_t report = (uint8_t)c;
					uint32_t n;

					turned_off[c] = true;
					__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
					say("syna: report %#x comes %u times a second; DISABLE_REPORT: %s\n", c, per_second[c],
					    command_with(CMD_DISABLE_REPORT, &report, 1, &n, 200) ? "ok" : "refused");
					__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
				}
				per_second[c] = 0;
			}
		}
		if (now - status >= 30000000) {
			status = now;
			say("syna: so far %u messages (%u touch reports, %u other) in %u looks, %u bad, %u resets; "
			    "%u finger positions, the last at %u, %u; attention line %s\n", seen.messages, seen.touch_reports,
			    seen.other, seen.looks, seen.bad, seen.resets, seen.touches, seen.last_x, seen.last_y,
			    gpio_get(PIN_ATTN) ? "high" : "low");
		}
		sleep_us(poll_us);
	}
	thread_terminate(current_thread());
}

/*
 * At the run's end and on a panic's way out (osfmk/arm64/loader_return.c): stop polling, wait briefly for any
 * in-flight SPI transfer, hold the chip in reset, withdraw supplies without RPMh's lock and restore the pins.
 */
void
hakios_synaptics_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	if (tlmm == 0 || !(__atomic_load_n(&pins_recorded, __ATOMIC_SEQ_CST) || io_supply_at || analog_supply_at)) {
		return;
	}
	for (unsigned i = 0; i < 100 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);
	}
	power_off();
	say("syna: at the run's end: %u touch reports in %u looks; held in reset, supplies %s\n",
	    seen.touch_reports, seen.looks, (io_supply_at || analog_supply_at) ? "STILL ASKED FOR" : "off");
}

void
hakios_synaptics_init(void)
{
	int32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	looking_only = enabled == -1;
	if (hakios_board()->pins.tlmm == 0) {
		say("touch: disabled: the SoC file does not say where the pins are (pins { })\n");
		return;
	}
	if ((WIRED->io_supply != NULL || WIRED->analog_supply != NULL) &&
	    (hakios_board()->rpmh.cmd_db == 0 || hakios_board()->rpmh.rsc == 0)) {
		say("touch: disabled: touch-spi { } names a supply without rpmh { }\n");
		return;
	}
	if (WIRED->miso == WIRED->mosi || WIRED->reset == WIRED->interrupt) {
		say("touch: disabled: the board file does not say how the controller is wired (touch-spi { })\n");
		return;
	}
	if (WIRED->max_x != 0 && WIRED->max_y != 0) {
		max_x = WIRED->max_x - 1;
		max_y = WIRED->max_y - 1;
	}
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("syna_swap", &swap_axes, sizeof(swap_axes));
	PE_parse_boot_argn("syna_dump", &dump, sizeof(dump));
	PE_parse_boot_argn("syna_gap_us", &gap_us, sizeof(gap_us));
	if (gap_us > 20000) {
		gap_us = 200;
	}
	if (kernel_thread_start(syna_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
