/*
 * A Synaptics TCM touch screen on SPI (chenfeng: S3905S, TouchComm 1.5.0 as
 * Android's synaptics_tcm reports it; the chip boots its own flash -- Android
 * works with the reflash image missing, so no firmware is uploaded here).
 * Protocol from Linux's synaptics_tcm driver (command/message framing,
 * identify, application info, touch report configuration) and this project's
 * synaptics_report.h (the custom ten-contact report the Ace 6T reference
 * driver configures). Only with touchscreen=1 on a board that lists
 * "touch-synaptics"; which serial engine, clocks, pins and supplies is the
 * board file's touch { } (the numbers named in comments are chenfeng's).
 * touchscreen=-1 brings the controller up the same way and logs its reports
 * and positions, but posts nothing: the bring-up look for this chip, whose
 * identify answer is the first thing to prove. (Unlike fts.c's -1, this
 * powers and configures the controller; it only withholds the touches.)
 * Polling replaces Linux IRQ delivery; the interrupt pin is polled, low =
 * a message is waiting.
 *
 * The board's touch { } for this chip: analog_supply is the analog rail's
 * RPMh name (chenfeng: PMXR2230 L14, "ldob14", 3.3 V) and analog_enable is
 * the pin that switches the I/O rail (chenfeng: gpio46, the fixed
 * touch_avdd_vreg wired as iovdd-supply); there is no io_supply name.
 * coordinates are the panel's size; reports carry pixels << 4 (chenfeng
 * hardware, 2026-12-20: y reached 43999 of 2750 << 4), so the fallback
 * largest x/y is the panel size << 4 until the application info says the
 * controller's own maxima in the same units. Reports carry only the
 * contacts present, 5 bytes each; release is a 0-byte report.
 *
 * SPI transport is GPIO bitbang mode 0 by default. The serial engine
 * (GENI) path needs the board's clock offsets/votes, which for cliffs'
 * qup0_se4 are UNVERIFIED placeholders in the board file (no gcc-cliffs
 * offsets are published); synaptics_geni=1 tries them anyway, and any
 * failure falls back to bitbang. Do not trust a GENI failure or success
 * until the clock numbers are verified against the phone.
 *
 * When bring-up fails, when the polling gives up, and at the run's end (and
 * on a panic's way out) the controller is powered off as far as this driver
 * powered it: held in reset, the analog vote withdrawn, the I/O enable pin
 * low, the clock votes this driver added (only those) dropped, and its pins
 * configured as bring-up found them.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>
#include <sys/systm.h>

static vm_offset_t tlmm, gcc, se;

/* As in bsd/dev/board/input/fts.c: `busy' around each transaction, `leaving' stops new
 * ones, `in_transfer' marks chip select asserted. */
static bool leaving, busy, in_transfer;

#define DARWIN_MMIO_SYNC
#include "kernel.h"
#include "board.h"
#include "mmio.h"
#include "time.h"
#include "synaptics_report.h"

static void
syn_wait_us(uint32_t us)
{
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		spin_us(us);
	} else {
		sleep_us(us);
	}
}
#define sleep_us syn_wait_us            /* (for RPMh's and the serial engine's waits, included below) */

#include "log.h"
#define printf darwin_say

static char sleep_event;
static void
syn_sleep_ms(uint32_t ms)
{
	assert_wait_timeout((event_t)&sleep_event, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

/* ---- pins (TLMM) ------------------------------------------------------------------------------- */

#define TLMM_PHYS               (darwin_board()->pins.tlmm)
#define DARWIN_TLMM             tlmm
#include "tlmm.h"

#define WIRED                   (&darwin_board()->touch)
#define PIN_DATA0               ((unsigned)WIRED->data_in)      /* MISO, gpio16 */
#define PIN_DATA1               ((unsigned)WIRED->data_out)     /* MOSI, gpio17 */
#define PIN_CLK                 ((unsigned)WIRED->clock)        /* gpio18 */
#define PIN_CS                  ((unsigned)WIRED->chip_select)  /* gpio19 */
#define PIN_INT                 ((unsigned)WIRED->interrupt)    /* gpio129, low = message waiting */
#define PIN_RESET               ((unsigned)WIRED->reset)        /* gpio128, low = in reset */
#define PIN_IO_ENABLE           ((unsigned)WIRED->analog_enable) /* gpio46: switches the I/O rail */
#define PIN_FUNCTION_SPI        1

/* ---- the analog supply (RPMh) -------------------------------------------------------------------- */

#include "soc.h"                     /* RPMh, and a regulator of its on and off */

static uint32_t analog_supply_at;

/* One of the board's regulators on; what went wrong is said. */
static bool
supply_on(const char *name, uint32_t millivolts, uint32_t *voted)
{
	const char *const problem = darwin_soc_regulator_on(name, millivolts, voted);

	if (problem != NULL) {
		printf("synaptics: regulator %s: %s\n", name, problem);
		return false;
	}
	printf("synaptics: regulator %s at %#x: %u mV\n", name, *voted, millivolts);
	return true;
}

/* this driver's vote for a supply withdrawn, if it voted */
static void
supply_off(const char *name, uint32_t *voted)
{
	const char *problem;

	if (*voted == 0) {
		return;
	}
	problem = darwin_soc_regulator_off(voted, __atomic_load_n(&leaving, __ATOMIC_SEQ_CST));
	printf("synaptics: regulator %s: %s\n", name, problem == NULL ? "vote withdrawn" : problem);
}

/* ---- clocks (GCC), only for the opt-in GENI path -------------------------------------------------- */

#define GCC_PHYS                (darwin_board()->clocks.gcc)
#define GCC_SIZE                0x100000UL
#define GCC_VOTE                (gcc + WIRED->vote_register)
#define VOTE_QUP_CORE_2X        (1u << WIRED->vote[0])
#define VOTE_QUP_CORE           (1u << WIRED->vote[1])
#define VOTE_QUP_M_AHB          (1u << WIRED->vote[2])
#define VOTE_QUP_S_AHB          (1u << WIRED->vote[3])
#define VOTE_SE                 (1u << WIRED->vote[4])
#define GCC_QUP_M_AHB_CBCR      (gcc + WIRED->m_ahb_clock)
#define GCC_QUP_S_AHB_CBCR      (gcc + WIRED->s_ahb_clock)
#define GCC_SE_CBCR             (gcc + WIRED->se_clock)
#define GCC_SE_CMD              (gcc + WIRED->se_clock + 0x04)
#define GCC_SE_CFG              (gcc + WIRED->se_clock + 0x08)
#define GCC_SE_DFSR             (gcc + WIRED->se_clock + 0x18)
#define GCC_SE_PERF_CFG(l)      (gcc + WIRED->se_clock + 0x20 + 4 * (l))
#define GCC_SE_PERF_M(l)        (gcc + WIRED->se_clock + 0x60 + 4 * (l))
#define GCC_SE_PERF_N(l)        (gcc + WIRED->se_clock + 0xa0 + 4 * (l))
#define CLOCK_OFF               (1u << 31)

#include "qcom_cc.h"

static uint32_t se_source_hz, se_clock_select;
static struct darwin_cc gcc_cc = { .name = "gcc" };
static struct darwin_cc_journal gcc_journal;

#define GENI_SPI_NAME           "synaptics"
#include "geni_spi.h"

/* UNVERIFIED on cliffs (see the head): only reached with synaptics_geni=1. */
static bool
clocks_on(uint32_t target_hz)
{
	static const struct darwin_cc_rcg xo = { .source = 0, .halves = 2 };
	const uint32_t wrapper_votes = VOTE_QUP_CORE_2X | VOTE_QUP_CORE | VOTE_QUP_M_AHB | VOTE_QUP_S_AHB;

	printf("synaptics: GENI clocks are UNVERIFIED placeholders (vote %#x, clocks %#x %#x %#x)\n",
	    WIRED->vote_register, WIRED->m_ahb_clock, WIRED->s_ahb_clock, WIRED->se_clock);
	gcc_cc.base = gcc;
	(void)darwin_cc_votes_on(&gcc_journal, &gcc_cc, WIRED->vote_register, wrapper_votes, "qup wrapper");
	if (rd(GCC_SE_DFSR) & 1) {
		for (uint32_t level = 0; level < 8; level++) {
			uint32_t hz = rcg_rate(rd(GCC_SE_PERF_CFG(level)), rd(GCC_SE_PERF_M(level)),
			    rd(GCC_SE_PERF_N(level)));

			if (hz >= target_hz && (se_source_hz == 0 || hz < se_source_hz)) {
				se_source_hz = hz;
				se_clock_select = level;
			}
		}
		if (se_source_hz == 0) {
			printf("synaptics: no usable preset clock rate\n");
			return false;
		}
	} else {
		if (!darwin_cc_rcg_set(&gcc_journal, &gcc_cc, WIRED->se_clock + 0x04, &xo, 8, "se")) {
			printf("synaptics: the serial engine's clock does not take its configuration (%#x)\n",
			    rd(GCC_SE_CMD));
			return false;
		}
		se_source_hz = XO_HZ;
		se_clock_select = 0;
	}
	(void)darwin_cc_votes_on(&gcc_journal, &gcc_cc, WIRED->vote_register, VOTE_SE, "se");
	const uint32_t votes = wrapper_votes | VOTE_SE;
	if ((rd(GCC_VOTE) & votes) != votes) {
		printf("synaptics: GCC clock votes not accepted (%#x)\n", rd(GCC_VOTE));
		return false;
	}
	for (int i = 0; i < 1000; i++) {
		if (darwin_cc_cbcr_ready(rd(GCC_QUP_M_AHB_CBCR)) &&
		    darwin_cc_cbcr_ready(rd(GCC_QUP_S_AHB_CBCR)) && !(rd(GCC_SE_CBCR) & CLOCK_OFF)) {
			return true;
		}
		sleep_us(10);
	}
	printf("synaptics: clocks stay off: %#x %#x %#x\n", rd(GCC_QUP_M_AHB_CBCR), rd(GCC_QUP_S_AHB_CBCR),
	    rd(GCC_SE_CBCR));
	return false;
}

/* ---- SPI: GPIO bitbang mode 0 by default, the serial engine behind a boot-arg ---- */

#define SE_PHYS                 ((vm_offset_t)WIRED->serial_engine)
#define SE_SIZE                 0x4000UL

static void
syn_bitbang_init(void)
{
	gpio_output(PIN_CS, true, PULL_NONE, 6);
	gpio_output(PIN_CLK, false, PULL_NONE, 6);
	gpio_output(PIN_DATA1, false, PULL_NONE, 6);
	gpio_configure(PIN_DATA0, 0, PULL_NONE, 6, false);
}

static bool
syn_bitbang_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	gpio_set(PIN_CS, false);
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0, in = 0;
		for (int bit = 7; bit >= 0; bit--) {
			gpio_set(PIN_DATA1, (out >> bit) & 1);
			sleep_us(1);
			gpio_set(PIN_CLK, true);
			sleep_us(1);
			in = (uint8_t)((in << 1) | gpio_get(PIN_DATA0));
			gpio_set(PIN_CLK, false);
		}
		if (rx) { rx[i] = in; }
	}
	gpio_set(PIN_CS, true);
	return true;
}

static bool (*spi_transfer)(const uint8_t *, uint8_t *, uint32_t) = syn_bitbang_transfer;
static uint32_t flip, trace, use_geni, spi_hz = 10000000;
static bool looking_only;               /* touchscreen=-1: log, never post */
static unsigned max_x = 1236 << 4, max_y = 2750 << 4;  /* report units: board pixels << 4, until app info */
static struct { bool down; uint32_t x, y; } contact[SYNAPTICS_CONTACTS];
static struct { uint32_t polls, reports, bad, positions, messages; } seen;

/* ---- TouchComm protocol ----------------------------------------------------------------------------
 * Command (one CS frame): [command, length low, length high, payload...].
 * Message (one CS frame per chunk, dummy bytes clocked out):
 * [0xa5, code, length low, length high, payload..., 0x5a]; a chunk is at
 * most 64 bytes including its header, continued chunks carry a two-byte
 * header [0xa5, 0x03] and up to 62 stream bytes. Code <= 0x0f or 0xff is a
 * status (0 idle, 1 ok, 2 busy, 3 continued read, 0x0f error, 0xff
 * invalid); code >= 0x10 is a report id (0x10 identify, 0x11 touch).
 * The SPI framing of the I2C-defined protocol is the assumption to prove:
 * first bytes are logged whenever the marker does not match.
 */
#define TCM_MARKER              0xa5
#define TCM_END                 0x5a
#define TCM_CHUNK               64
#define TCM_PAYLOAD_MAX         512
#define TCM_CMD_IDENTIFY        0x02
#define TCM_CMD_ENABLE_REPORT   0x05
#define TCM_CMD_DISABLE_REPORT  0x06
#define TCM_CMD_GET_APP_INFO    0x20
#define TCM_CMD_GET_TOUCH_CFG   0x25
#define TCM_CMD_SET_TOUCH_CFG   0x26
#define TCM_REPORT_IDENTIFY     0x10
#define TCM_REPORT_TOUCH        0x11
#define TCM_STATUS_IDLE         0x00
#define TCM_STATUS_OK           0x01
#define TCM_STATUS_BUSY         0x02
#define TCM_STATUS_CONTINUED    0x03

static uint8_t msg_payload[TCM_PAYLOAD_MAX];
static uint8_t msg_code;
static unsigned msg_length;
static unsigned raw_logged;

static bool
syn_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	bool ok;

	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		return false;
	}
	__atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
	ok = spi_transfer(tx, rx, length);
	__atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
	sleep_us(50);                   /* chip select high between frames */
	return ok;
}

/* Read one whole message into msg_code/msg_payload/msg_length.
 * False: no well-formed message (the raw head is logged, a few times). */
static bool
tcm_read_message(void)
{
	static uint8_t chunk[TCM_CHUNK], stream[TCM_PAYLOAD_MAX + 8];
	unsigned have = 0, want;

	memset(chunk, 0, sizeof(chunk));
	if (!syn_transfer(NULL, chunk, TCM_CHUNK)) {
		return false;
	}
	if (chunk[0] != TCM_MARKER) {
		if (raw_logged < 8) {
			raw_logged++;
			printf("synaptics: no message marker: %02x %02x %02x %02x %02x %02x %02x %02x (IRQ %s)\n",
			    chunk[0], chunk[1], chunk[2], chunk[3], chunk[4], chunk[5], chunk[6], chunk[7],
			    gpio_get(PIN_INT) ? "high" : "low");
		}
		return false;
	}
	msg_code = chunk[1];
	if (msg_code == TCM_STATUS_IDLE || msg_code == TCM_STATUS_BUSY || msg_code == TCM_STATUS_CONTINUED) {
		msg_length = 0;
		seen.messages++;
		return true;            /* header only, whatever the length field says */
	}
	want = chunk[2] | ((unsigned)chunk[3] << 8);
	if (want > TCM_PAYLOAD_MAX) {
		printf("synaptics: message code %#x claims %u payload bytes; dropped\n", msg_code, want);
		return false;
	}
	/* stream: payload bytes then the 0x5a end marker */
	while (have < want + 1) {
		unsigned take = want + 1 - have;
		const uint8_t *from;

		if (have == 0) {
			from = chunk + 4;
			if (take > TCM_CHUNK - 4) { take = TCM_CHUNK - 4; }
		} else {
			memset(chunk, 0, sizeof(chunk));
			if (!syn_transfer(NULL, chunk, TCM_CHUNK) || chunk[0] != TCM_MARKER ||
			    chunk[1] != TCM_STATUS_CONTINUED) {
				printf("synaptics: continued chunk lost at %u of %u (%02x %02x)\n",
				    have, want + 1, chunk[0], chunk[1]);
				return false;
			}
			from = chunk + 2;
			if (take > TCM_CHUNK - 2) { take = TCM_CHUNK - 2; }
		}
		memcpy(stream + have, from, take);
		have += take;
	}
	if (stream[want] != TCM_END) {
		if (raw_logged < 8) {
			raw_logged++;
			printf("synaptics: message code %#x ends %#x, not %#x\n", msg_code, stream[want], TCM_END);
		}
		return false;
	}
	memcpy(msg_payload, stream, want);
	msg_length = want;
	seen.messages++;
	return true;
}

static void syn_report_touch(const uint8_t *payload, unsigned length);
static void syn_log_identify(const uint8_t *payload, unsigned length);

/* A message that is not the answer being waited for: touch reports are
 * still posted (or logged, looking only), identify is logged. */
static void
tcm_dispatch(void)
{
	if (msg_code == TCM_REPORT_TOUCH) {
		syn_report_touch(msg_payload, msg_length);
	} else if (msg_code == TCM_REPORT_IDENTIFY) {
		syn_log_identify(msg_payload, msg_length);
	} else if (msg_code >= 0x10) {
		printf("synaptics: report %#x, %u bytes\n", msg_code, msg_length);
	}
}

/* Send a command; wait for its answer. want_report != 0: that report's
 * payload is left in msg_payload. want_report == 0: an ok/idle status is
 * the answer. False on error status or timeout (500 ms). */
static bool
tcm_command(uint8_t command, const uint8_t *payload, unsigned length, uint8_t want_report)
{
	static uint8_t frame[3 + 64];
	uint64_t deadline;

	if (length > 64) {
		return false;
	}
	frame[0] = command;
	frame[1] = (uint8_t)length;
	frame[2] = (uint8_t)(length >> 8);
	if (length) {
		memcpy(frame + 3, payload, length);
	}
	if (!syn_transfer(frame, NULL, 3 + length)) {
		printf("synaptics: command %#x: SPI transfer failed\n", command);
		return false;
	}
	deadline = now_us() + 500000;
	while (now_us() < deadline && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		/* Read only when IRQ says a message waits, as Linux does. The
		 * first chenfeng run read every 15 ms regardless: every read
		 * with IRQ high returned idle, no command asking for a report
		 * (identify/app-info/config) was ever answered, and the
		 * ack-only commands "succeeded" on those idle reads. */
		if (!gpio_get(PIN_INT)) {
			if (tcm_read_message()) {
				if (want_report != 0 && msg_code == want_report) {
					return true;
				}
				if (msg_code == TCM_STATUS_OK || msg_code == TCM_STATUS_IDLE) {
					if (want_report == 0) {
						return true;
					}
					/* an ack before the report: keep waiting */
				} else if (msg_code == 0x0f || msg_code == 0xff) {
					printf("synaptics: command %#x answered error status %#x\n",
					    command, msg_code);
					return false;
				} else if (msg_code != TCM_STATUS_BUSY) {
					tcm_dispatch();
				}
			}
		}
		syn_sleep_ms(15);
	}
	printf("synaptics: command %#x: no answer in 500 ms (IRQ %s)\n", command,
	    gpio_get(PIN_INT) ? "high" : "low");
	return false;
}

static void
syn_log_identify(const uint8_t *payload, unsigned length)
{
	char part[17];
	unsigned i;

	if (length < 18) {
		printf("synaptics: identify report short: %u bytes\n", length);
		return;
	}
	for (i = 0; i < 16; i++) {
		uint8_t c = payload[2 + i];
		part[i] = c >= 0x20 && c < 0x7f ? (char)c : '.';
	}
	part[16] = 0;
	printf("synaptics: identify: TouchComm version byte %#x, mode %u (%s), part \"%s\"\n",
	    payload[0], payload[1], payload[1] == 1 ? "application" : "NOT application", part);
	if (payload[1] != 1) {
		printf("synaptics: bootloader mode: firmware upload would be needed and none is available; "
		    "Android runs this chip from its own flash, so check power/reset/SPI first\n");
	}
}

/* The custom report synaptics_report.h parses: for each of ten objects,
 * index 4 bits, classification 4, x 16, y 16 (5 bytes). */
static const uint8_t touch_config[] = {
	1 /* FOREACH_OBJECT */, 6 /* OBJECT_N_INDEX */, 4,
	7 /* CLASSIFICATION */, 4,
	8 /* X_POSITION */, 16,
	9 /* Y_POSITION */, 16,
	3 /* FOREACH_END */, 0 /* END */
};

static void
syn_release(void)
{
	for (unsigned id = 0; id < SYNAPTICS_CONTACTS; id++) {
		if (contact[id].down) {
			if (!looking_only) {
				darwin_touch_post(DARWIN_TOUCH_UP, id, contact[id].x, contact[id].y);
			}
			contact[id].down = false;
		}
	}
}

static void
syn_report_touch(const uint8_t *payload, unsigned length)
{
	struct synaptics_contact frame[SYNAPTICS_CONTACTS];

	if (trace && seen.reports < 4 && length >= SYNAPTICS_CONTACT_BYTES) {
		printf("synaptics: touch report %u bytes: %02x %02x %02x %02x %02x\n",
		    length, payload[0], payload[1], payload[2], payload[3], payload[4]);
	}
	if (!synaptics_parse_contacts(payload, length, max_x, max_y, frame)) {
		seen.bad++;
		if (seen.bad <= 4) {
			printf("synaptics: touch report rejected: %u bytes (want a multiple of %u, at most %u), max %ux%u\n",
			    length, SYNAPTICS_CONTACT_BYTES,
			    SYNAPTICS_CONTACTS * SYNAPTICS_CONTACT_BYTES, max_x, max_y);
		}
		return;
	}
	seen.reports++;
	for (unsigned id = 0; id < SYNAPTICS_CONTACTS; id++) {
		if (!frame[id].active) {
			if (contact[id].down) {
				if (looking_only || trace) {
					printf("synaptics: finger %u UP at %u,%u%s\n", id, contact[id].x,
					    contact[id].y, looking_only ? " (not posted)" : "");
				}
				if (!looking_only) {
					darwin_touch_post(DARWIN_TOUCH_UP, id, contact[id].x, contact[id].y);
				}
				contact[id].down = false;
			}
			continue;
		}
		uint32_t x = frame[id].x, y = frame[id].y;      /* already 0..65535 */
		if (flip & 1) { x = 65535 - x; }
		if (flip & 2) { y = 65535 - y; }
		if (!contact[id].down) {
			if (looking_only || (trace && seen.positions < 40)) {
				printf("synaptics: finger %u DOWN at %u,%u%s\n", id, x, y,
				    looking_only ? " (not posted)" : "");
			}
			if (!looking_only) {
				darwin_touch_post(DARWIN_TOUCH_DOWN, id, x, y);
			}
		} else if (contact[id].x != x || contact[id].y != y) {
			if (looking_only && seen.positions < 200) {
				printf("synaptics: finger %u MOVE to %u,%u (not posted)\n", id, x, y);
			}
			if (!looking_only) {
				darwin_touch_post(DARWIN_TOUCH_MOVE, id, x, y);
			}
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
		seen.positions++;
	}
}

static void
syn_reset(void)
{
	gpio_set(PIN_RESET, false);
	syn_sleep_ms(10);               /* reset-active-ms */
	gpio_set(PIN_RESET, true);
	syn_sleep_ms(200);              /* reset-delay-ms */
}

/* Drain whatever the chip sends on its own after reset (the identify
 * report), for up to a second while IRQ says something is waiting. */
static bool
syn_drain_startup(void)
{
	bool identified = false;

	for (unsigned i = 0; i < 100 && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); i++) {
		if (gpio_get(PIN_INT)) {
			if (identified || i > 20) {
				break;
			}
			syn_sleep_ms(10);
			continue;
		}
		if (tcm_read_message()) {
			if (msg_code == TCM_REPORT_IDENTIFY) {
				syn_log_identify(msg_payload, msg_length);
				identified = msg_length >= 18 && msg_payload[1] == 1;
			} else {
				tcm_dispatch();
			}
		} else {
			syn_sleep_ms(10);
		}
	}
	return identified;
}

static bool
syn_probe(void)
{
	/* The identify report is sent at startup; ask again explicitly too. */
	bool identified = syn_drain_startup();

	if (tcm_command(TCM_CMD_IDENTIFY, NULL, 0, TCM_REPORT_IDENTIFY)) {
		syn_log_identify(msg_payload, msg_length);
		identified = msg_length >= 18 && msg_payload[1] == 1;
		if (!identified) {
			return false;
		}
	} else if (!identified) {
		printf("synaptics: no identify answer; check power (ldob14 + gpio%u), reset gpio%u, "
		    "SPI pins %u-%u, IRQ gpio%u level\n", PIN_IO_ENABLE, PIN_RESET, PIN_DATA0, PIN_CS, PIN_INT);
		return false;
	}

	/* GET_APP_INFO's answer carries code 0x20; ask for it by that code. */
	if (tcm_command(TCM_CMD_GET_APP_INFO, NULL, 0, TCM_CMD_GET_APP_INFO) && msg_length >= 46) {
		unsigned app_max_x = synaptics_le16(msg_payload + 32);
		unsigned app_max_y = synaptics_le16(msg_payload + 34);

		printf("synaptics: app info: version %#x status %#x max_x %u max_y %u max_objects %u "
		    "buttons %u rows %u cols %u\n", synaptics_le16(msg_payload),
		    synaptics_le16(msg_payload + 2), app_max_x, app_max_y,
		    synaptics_le16(msg_payload + 36), synaptics_le16(msg_payload + 38),
		    synaptics_le16(msg_payload + 40), synaptics_le16(msg_payload + 42));
		if (app_max_x > 0 && app_max_x <= 65535 && app_max_y > 0 && app_max_y <= 65535) {
			max_x = app_max_x;
			max_y = app_max_y;
		} else {
			printf("synaptics: app info coordinates unusable; keeping board's %ux%u\n",
			    max_x, max_y);
		}
	} else {
		printf("synaptics: no application info; keeping board coordinates %ux%u\n", max_x, max_y);
	}

	if (tcm_command(TCM_CMD_GET_TOUCH_CFG, NULL, 0, TCM_CMD_GET_TOUCH_CFG)) {
		printf("synaptics: touch report config as found: %u bytes:", msg_length);
		for (unsigned i = 0; i < msg_length && i < 24; i++) {
			printf(" %u", msg_payload[i]);
		}
		printf("\n");
	}
	if (!tcm_command(TCM_CMD_SET_TOUCH_CFG, touch_config, sizeof(touch_config), 0)) {
		printf("synaptics: SET_TOUCH_REPORT_CONFIG refused; reports keep the firmware's own "
		    "format (chenfeng's default is the same 5 bytes per present contact)\n");
	} else if (tcm_command(TCM_CMD_GET_TOUCH_CFG, NULL, 0, TCM_CMD_GET_TOUCH_CFG)) {
		bool same = msg_length == sizeof(touch_config) &&
		    memcmp(msg_payload, touch_config, sizeof(touch_config)) == 0;

		printf("synaptics: touch report config %s the custom ten-contact format (%u bytes)\n",
		    same ? "is" : "is NOT", msg_length);
	}
	{
		uint8_t report_id = TCM_REPORT_TOUCH;

		if (!tcm_command(TCM_CMD_ENABLE_REPORT, &report_id, 1, 0)) {
			printf("synaptics: ENABLE_REPORT touch refused\n");
			return false;
		}
	}
	printf("synaptics: touch reports enabled, coordinates %ux%u\n", max_x, max_y);
	return true;
}

/* ---- power off / bring up -------------------------------------------------------------------------- */

#define PINS                    7
static unsigned pin_number[PINS];
static uint32_t pin_found_cfg[PINS], pin_found_io[PINS];
static bool pins_found;

static void
pins_record(void)
{
	const unsigned pins[PINS] = { PIN_DATA0, PIN_DATA1, PIN_CLK, PIN_CS, PIN_INT, PIN_RESET, PIN_IO_ENABLE };

	for (unsigned i = 0; i < PINS; i++) {
		pin_number[i] = pins[i];
		pin_found_cfg[i] = rd(GPIO_CFG(pins[i]));
		pin_found_io[i] = rd(GPIO_IO(pins[i]));
	}
	__atomic_store_n(&pins_found, true, __ATOMIC_SEQ_CST);
}

static void
syn_power_off(void)
{
	uint32_t dropped = 0;

	for (unsigned i = 0; i < gcc_journal.count; i++) {
		dropped |= gcc_journal.entry[i].kind == CC_KIND_VOTE ? gcc_journal.entry[i].bit : 0;
	}
	if (!__atomic_load_n(&pins_found, __ATOMIC_SEQ_CST)) {
		return;
	}
	gpio_output(PIN_RESET, false, PULL_UP, 8);
	supply_off(WIRED->analog_supply, &analog_supply_at);
	gpio_output(PIN_IO_ENABLE, false, PULL_NONE, 2);
	(void)darwin_cc_undo(&gcc_journal);
	for (unsigned i = 0; i < PINS; i++) {
		if (pin_number[i] != PIN_RESET) {
			wr(GPIO_IO(pin_number[i]), pin_found_io[i] & 2);
		}
		wr(GPIO_CFG(pin_number[i]), pin_found_cfg[i]);
	}
	__atomic_store_n(&pins_found, false, __ATOMIC_SEQ_CST);
	printf("synaptics: powered off: in reset, clock votes %#x dropped, pins as found\n", dropped);
}

static bool
syn_bring_up(void)
{
	printf("synaptics: serial engine at %#x; reset gpio%u, IRQ gpio%u, I/O enable gpio%u; analog %s; %s\n",
	    WIRED->serial_engine, PIN_RESET, PIN_INT, PIN_IO_ENABLE, WIRED->analog_supply,
	    looking_only ? "looking only (touchscreen=-1): reports logged, nothing posted" : "posting touches");
	pins_record();
	gpio_output(PIN_RESET, false, PULL_UP, 8);
	gpio_configure(PIN_INT, 0, PULL_UP, 8, false);
	/* I/O rail first (gpio46 fixed regulator), then analog 3.3 V; 50 ms
	 * power delay before reset is released (the phone tree's numbers). */
	gpio_output(PIN_IO_ENABLE, true, PULL_NONE, 2);
	syn_sleep_ms(1);
	if (!supply_on(WIRED->analog_supply, 3300, &analog_supply_at)) {
		return false;
	}
	syn_sleep_ms(50);

	if (use_geni) {
		const char *problem = "SPI clocks unavailable";

		if (clocks_on(spi_hz)) {
			printf("synaptics: GENI firmware %#x, interface %#x, parameters %#x\n",
			    rd(GENI_FW_REVISION_RO), rd(GENI_IF_DISABLE_RO), rd(SE_HW_PARAM_0));
			problem = geni_spi_init(spi_hz);
		}
		if (problem == NULL) {
			gpio_configure(PIN_DATA0, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
			gpio_configure(PIN_DATA1, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
			gpio_configure(PIN_CLK, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
			gpio_configure(PIN_CS, PIN_FUNCTION_SPI, PULL_NONE, 6, false);
			spi_transfer = geni_transfer;
			syn_reset();
			if (syn_probe()) {
				printf("synaptics: GENI SPI ready (clocks still UNVERIFIED)\n");
				return true;
			}
			printf("synaptics: GENI probe failed; falling back to GPIO SPI\n");
		} else {
			printf("synaptics: %s; trying GPIO SPI mode 0\n", problem);
		}
	}
	spi_transfer = syn_bitbang_transfer;
	syn_bitbang_init();
	syn_reset();
	if (syn_probe()) {
		printf("synaptics: GPIO SPI ready: MISO gpio%u, MOSI gpio%u, CLK gpio%u, CS gpio%u\n",
		    PIN_DATA0, PIN_DATA1, PIN_CLK, PIN_CS);
		return true;
	}
	gpio_set(PIN_CS, true);
	return false;
}

/* ---- polling thread ---------------------------------------------------------------------------------- */

static bool
syn_begin(void)
{
	__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		return false;
	}
	return true;
}

static void
syn_done(void)
{
	__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
}

/*
 * The recoveries made are forgotten after a minute without trouble, as fts.c's and ft5x06.c's are: counted for the whole
 * run, three static discharges in a week turned the touch screen off until the next boot.
 */
#define TROUBLE_RECOVERIES      3
#define TROUBLE_FORGOTTEN_US    (60 * 1000000ull)

/* messages in a row that could not be read, recoveries made, since when a message waits, and the last trouble */
static struct { unsigned failures, recoveries; uint64_t irq_low_since, last_us; } trouble;

static void
syn_heard(void)
{
	trouble.failures = 0;
	if (trouble.recoveries != 0 && now_us() - trouble.last_us >= TROUBLE_FORGOTTEN_US) {
		trouble.recoveries = 0;
	}
}

/* The controller set up again, after a reset or as it is; false: it was often enough, or it does not answer. */
static bool
syn_recover(bool reset)
{
	syn_release();
	trouble.last_us = now_us();
	if (trouble.recoveries++ >= TROUBLE_RECOVERIES) {
		return false;
	}
	if (reset) {
		syn_reset();
	}
	if (!syn_probe()) {
		return false;
	}
	trouble.failures = 0;
	trouble.irq_low_since = 0;
	return true;
}

/* One look; false: given up. Reports arrive on change, so a held finger
 * is silence, not a lift: only an UP report (or recovery) lifts. */
static bool
syn_poll(unsigned tick)
{
	bool restarted = false;

	seen.polls++;
	if (!gpio_get(PIN_INT)) {
		if (trouble.irq_low_since == 0) {
			trouble.irq_low_since = now_us();
		}
		for (unsigned i = 0; i < 8 && !restarted && !gpio_get(PIN_INT); i++) {
			if (tcm_read_message()) {
				syn_heard();
				/* nobody asked who it is: it has begun anew (a discharge, a dip of its supply), and
				 * whatever it was told since its last reset -- to report touches, too -- is gone */
				restarted = msg_code == TCM_REPORT_IDENTIFY;
				tcm_dispatch();
			} else if (++trouble.failures >= 125) {
				break;
			}
		}
	} else {
		trouble.irq_low_since = 0;
	}
	if (restarted) {
		printf("synaptics: the controller has restarted by itself; previous recoveries %u/%u\n", trouble.recoveries,
		    TROUBLE_RECOVERIES);
		if (!syn_recover(false)) {
			return false;
		}
	} else if (trouble.failures >= 125 ||
	    (trouble.irq_low_since != 0 && now_us() - trouble.irq_low_since > 2000000 &&
	    trouble.failures > 0)) {
		printf("synaptics: %u consecutive unreadable messages; previous recoveries %u/%u\n",
		    trouble.failures, trouble.recoveries, TROUBLE_RECOVERIES);
		if (!syn_recover(true)) {
			return false;
		}
	}
	if (tick % (60 * 125) == 0) {
		printf("synaptics: polls %u, messages %u, touch reports %u, rejected %u, positions %u, IRQ %s\n",
		    seen.polls, seen.messages, seen.reports, seen.bad, seen.positions,
		    gpio_get(PIN_INT) ? "high" : "low");
	}
	return true;
}

static void
syn_thread(__unused void *parameter, __unused wait_result_t result)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	gcc = ml_io_map(GCC_PHYS, GCC_SIZE);
	se = ml_io_map(SE_PHYS, SE_SIZE);
	if (!syn_begin()) {
		thread_terminate(current_thread());
		return;
	}
	if (!tlmm || !gcc || !se || !syn_bring_up()) {
		printf("synaptics: touchscreen unavailable\n");
		syn_power_off();
		syn_done();
		thread_terminate(current_thread());
		return;
	}
	syn_done();
	printf("synaptics: touchscreen ready, %ux%u, ten contacts; polling IRQ gpio%u at 125 Hz%s\n",
	    max_x, max_y, PIN_INT, looking_only ? " (looking only)" : "");
	for (unsigned tick = 1; syn_begin(); tick++) {
		if (!syn_poll(tick)) {
			syn_release();
			printf("synaptics: stopped after repeated controller errors\n");
			syn_power_off();
			syn_done();
			break;
		}
		syn_done();
		syn_sleep_ms(8);
	}
	thread_terminate(current_thread());
}

void
darwin_synaptics_init(void)
{
	int32_t enabled = 0;
	thread_t thread;

	/* boot-arg touchscreen=1: the controller started, its touches posted to
	 * /dev/darwin-touch; -1: brought up and logged, nothing posted */
	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) { return; }
	looking_only = enabled == -1;
	/* (called only on a board that lists "touch-synaptics": bsd/dev/board/core/drivers.c) */
	if (darwin_board()->pins.tlmm == 0 || darwin_board()->clocks.gcc == 0 || darwin_board()->rpmh.cmd_db == 0) {
		printf("synaptics: disabled: the SoC file does not say where the pins, the clock controller and RPMh are (pins { }, clocks { }, rpmh { })\n");
		return;
	}
	if (WIRED->serial_engine == 0 || WIRED->analog_supply == NULL || WIRED->analog_enable < 0) {
		printf("synaptics: disabled: the board file does not say how the controller is wired (touch { }, with analog_supply and analog_enable)\n");
		return;
	}
	if (WIRED->max_x != 0 && WIRED->max_y != 0) {
		max_x = WIRED->max_x << 4;
		max_y = WIRED->max_y << 4;
	}
	/*
	 * touch_flip=N: bit 0 mirrors the touches left to right, bit 1 top to bottom.
	 * synaptics_trace=1: the first touches' positions and report heads, in the log.
	 * synaptics_geni=1: try the serial engine (board clock numbers UNVERIFIED) before GPIO SPI.
	 * synaptics_spi_hz=N: the GENI SPI clock, 1 to 10 MHz (default 10 MHz).
	 */
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("synaptics_trace", &trace, sizeof(trace));
	PE_parse_boot_argn("synaptics_geni", &use_geni, sizeof(use_geni));
	PE_parse_boot_argn("synaptics_spi_hz", &spi_hz, sizeof(spi_hz));
	if (spi_hz < 1000000 || spi_hz > 10000000) {
		printf("synaptics: invalid synaptics_spi_hz=%u (allowed 1..10 MHz)\n", spi_hz);
		return;
	}
	if (kernel_thread_start(syn_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("synaptics: cannot start touchscreen thread\n");
	}
}

void
darwin_synaptics_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 100 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);
	}
	if (!__atomic_load_n(&pins_found, __ATOMIC_SEQ_CST)) {
		return;
	}
	if (__atomic_load_n(&in_transfer, __ATOMIC_SEQ_CST)) {
		if (spi_transfer == geni_transfer) {
			printf("synaptics: at the run's end: a transfer cut off: the serial engine's command cancelled\n");
			geni_recover();
		} else {
			printf("synaptics: at the run's end: a transfer cut off: chip select raised\n");
			gpio_set(PIN_CS, true);
		}
	}
	syn_power_off();
}
