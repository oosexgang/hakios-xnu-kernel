/*
 * The Synaptics TouchComm driver (bsd/dev/board/input/synaptics.c), run as it is against a model of the controller behind the
 * SoC's pins: clocked bit by bit as the driver drives them, with its queue of messages, the interrupt low while one
 * waits, messages longer than a chunk continued, and nothing while it is without its supplies or in reset. The time is
 * the test's own, so that a minute without trouble passes at once. The model knows of the protocol what the driver's
 * comments and its runs on chenfeng say; it holds the driver to that and not to a chip.
 *
 *   touch_synaptics_test SCENARIO
 */
#include "fakekernel.h"

extern char log_text[];

/* ---- the time: passes by what is waited for, and a little at each look ---- */

static uint64_t model_ns = 1000000000ull;
static uint64_t model_time(void) { return model_ns += 20; }
static void model_wait(uint64_t ns) { model_ns += ns; }
#define mach_absolute_time              model_time
#define delay_for_interval(n, scale)    model_wait((uint64_t)(n) * (scale))
#define assert_wait_timeout(event, how, n, scale) model_wait((uint64_t)(n) * (scale))
#define thread_block(continuation)      ((void)0)

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static struct { uint32_t type, finger, x, y; } posted[64];
static unsigned posts;

void
darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	if (posts < 64) {
		posted[posts].type = type;
		posted[posts].finger = finger;
		posted[posts].x = x;
		posted[posts].y = y;
	}
	posts++;
}

#include "tlmm_model.h"
#undef PINS
#define TLMM_AT 0x0f100000u
uint32_t darwin_test_rd(vm_offset_t address) { return tlmm_model_rd(address); }
void darwin_test_wr(vm_offset_t address, uint32_t value) { tlmm_model_wr(address, value); }
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }

#include "regulator_model.h"
static bool supplied, no_supply;
static uint32_t regulator_at(const char *name) { return strcmp(name, "ldob14") == 0 ? 0x40000 : 0; }
static const char *
regulator_asked(const uint32_t *address, const uint32_t *value, unsigned count)
{
	if (no_supply) {
		return "refused";
	}
	CHECK(address[count == 3] == 0x40004, "the enable register");
	supplied = value[count == 3] != 0;
	return NULL;
}

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#include "board/board.h"

enum { MISO = 16, MOSI = 17, CLK = 18, CS = 19, IO = 46, RESET = 128, INT = 129 };
static struct darwin_board the_board = {
	.pins = { .tlmm = TLMM_AT }, .clocks = { .gcc = 0x00100000 }, .rpmh = { .cmd_db = 0x80860000 },
	.touch = { .serial_engine = 0x00990000, .data_in = MISO, .data_out = MOSI, .clock = CLK, .chip_select = CS, .interrupt = INT,
	    .reset = RESET, .analog_enable = IO, .analog_supply = "ldob14", .max_x = 1220, .max_y = 2712 },
};
const struct darwin_board *darwin_board(void) { return &the_board; }
#include "board/synaptics.c"
#undef printf

/* ---- the controller ---------------------------------------------------------------------------------------------- */

static struct {
	bool running, silent, bootloader, no_config;
	bool garbled;                           /* what it says cannot be read, until it starts again */
	bool reporting;                         /* it was told to report touches */
	uint8_t config[64];
	unsigned config_length, starts, enables;
	struct { uint8_t code; uint16_t length; uint8_t bytes[300]; } queue[16];
	unsigned head, tail, sent;              /* messages, and bytes of the first one's stream that are out */
	/* the frame under way */
	bool selected, clock;
	uint8_t in[80], out[TCM_CHUNK];
	unsigned bits;
} chip;

static void
interrupt(void)
{
	model.input[INT] = !(chip.running && chip.head != chip.tail) || chip.silent;
}

static void
say_message(uint8_t code, const void *bytes, uint16_t length)
{
	CHECK(chip.tail - chip.head < 16, "the model's queue is full");
	chip.queue[chip.tail % 16].code = code;
	chip.queue[chip.tail % 16].length = length;
	if (length != 0) {
		memcpy(chip.queue[chip.tail % 16].bytes, bytes, length);
	}
	chip.tail++;
	interrupt();
}

static void
say_identity(void)
{
	uint8_t identity[24] = { 1, chip.bootloader ? 0xb : 1, 'S', '3', '9', '0', '5', 'S' };

	say_message(TCM_REPORT_IDENTIFY, identity, sizeof(identity));
}

static void
start(void)
{
	chip.running = true;
	chip.garbled = false;
	chip.starts++;
	chip.head = chip.tail = chip.sent = 0;
	chip.reporting = false;
	chip.config_length = 0;
	say_identity();
}

static uint8_t
stream_byte(unsigned at)
{
	const unsigned length = chip.queue[chip.head % 16].length;

	return at < length ? chip.queue[chip.head % 16].bytes[at] : at == length ? TCM_END : 0;
}

/* what goes out if this frame turns out to be a read */
static void
frame_begins(void)
{
	unsigned header = 4, at = 0;

	memset(chip.in, 0, sizeof(chip.in));
	memset(chip.out, 0, sizeof(chip.out));
	chip.bits = 0;
	chip.out[0] = TCM_MARKER;
	if (chip.head == chip.tail) {
		chip.out[4] = TCM_END;
		return;
	}
	if (chip.sent == 0) {
		chip.out[1] = chip.queue[chip.head % 16].code;
		chip.out[2] = (uint8_t)chip.queue[chip.head % 16].length;
		chip.out[3] = (uint8_t)(chip.queue[chip.head % 16].length >> 8);
	} else {
		chip.out[1] = TCM_STATUS_CONTINUED;
		header = 2;
		at = chip.sent;
	}
	for (unsigned i = header; i < TCM_CHUNK; i++) {
		chip.out[i] = stream_byte(at + i - header);
	}
	if (chip.garbled) {
		chip.out[0] = 0xff;
	}
}

static void
command_done(const uint8_t *frame, unsigned length)
{
	uint8_t info[46] = { 0 };

	CHECK(length == 3u + (frame[1] | (unsigned)frame[2] << 8), "a command frame of %u bytes, %u said", length, frame[1]);
	switch (frame[0]) {
	case TCM_CMD_IDENTIFY:
		say_identity();
		break;
	case TCM_CMD_GET_APP_INFO:
		info[32] = 19520 & 0xff, info[33] = 19520 >> 8, info[34] = 43392 & 0xff, info[35] = 43392 >> 8;
		say_message(TCM_CMD_GET_APP_INFO, info, sizeof(info));
		break;
	case TCM_CMD_GET_TOUCH_CFG:
		say_message(TCM_CMD_GET_TOUCH_CFG, chip.config, (uint16_t)chip.config_length);
		break;
	case TCM_CMD_SET_TOUCH_CFG:
		if (chip.no_config) {
			say_message(0x0f, NULL, 0);
			break;
		}
		chip.config_length = length - 3;
		memcpy(chip.config, frame + 3, chip.config_length);
		say_message(TCM_STATUS_OK, NULL, 0);
		break;
	case TCM_CMD_ENABLE_REPORT:
		CHECK(length == 4 && frame[3] == TCM_REPORT_TOUCH, "which report");
		chip.reporting = true;
		chip.enables++;
		say_message(TCM_STATUS_OK, NULL, 0);
		break;
	default:
		say_message(0xff, NULL, 0);
		break;
	}
}

static void
frame_ends(void)
{
	const unsigned bytes = chip.bits / 8;

	CHECK(chip.bits % 8 == 0, "%u bits", chip.bits);
	if (chip.in[0] != 0) {
		command_done(chip.in, bytes);
	} else if (chip.head != chip.tail && bytes == TCM_CHUNK && !chip.garbled) {
		chip.sent += chip.sent == 0 ? TCM_CHUNK - 4 : TCM_CHUNK - 2;
		if (chip.sent > chip.queue[chip.head % 16].length) {
			chip.head++;
			chip.sent = 0;
		}
	}
	interrupt();
}

static bool level(unsigned pin) { return (model.io[pin] & 2) != 0; }

/* the pins have changed */
static void
pins_changed(void)
{
	const bool powered = supplied && level(IO) && level(RESET);

	if (!powered || !chip.running) {
		if (!powered) {
			chip.running = chip.selected = false;
			interrupt();
			model.input[MISO] = false;
			return;
		}
		start();
		chip.selected = !level(CS);
		chip.clock = level(CLK);
		return;
	}
	if (!level(CS) && !chip.selected) {
		chip.selected = true;
		chip.clock = level(CLK);
		CHECK(!chip.clock, "mode 0: the clock rests low");
		frame_begins();
	} else if (level(CS) && chip.selected) {
		chip.selected = false;
		frame_ends();
	} else if (chip.selected && level(CLK) != chip.clock) {
		chip.clock = level(CLK);
		if (chip.clock) {
			const unsigned byte = chip.bits / 8, bit = 7 - chip.bits % 8;

			if (byte < sizeof(chip.in)) {
				chip.in[byte] |= (uint8_t)(level(MOSI) << bit);
			}
			model.input[MISO] = !chip.silent && byte < TCM_CHUNK && (chip.out[byte] >> bit & 1);
			chip.bits++;
		}
	}
}

/* ---- the scenarios ------------------------------------------------------------------------------------------------ */

static void
power(void)
{
	tlmm_model_at(TLMM_AT);
	model.after_write = pins_changed;
	model.input[INT] = true;
	model.cfg[CS] = 0x1c4;
	model.cfg[RESET] = 0x0c1;
	tlmm = TLMM_AT;
	max_x = the_board.touch.max_x << 4;
	max_y = the_board.touch.max_y << 4;
}

static bool
up(void)
{
	power();
	return syn_bring_up();
}

static unsigned ticks;
static bool
polls(unsigned n)
{
	while (n-- > 0) {
		if (!syn_poll(++ticks)) {
			return false;
		}
		syn_sleep_ms(8);
	}
	return true;
}

/* one finger as the controller reports it, where its maxima are 19520 x 43392 */
static void
finger(unsigned id, unsigned x, unsigned y)
{
	const uint8_t report[5] = { (uint8_t)(1 << 4 | id), (uint8_t)x, (uint8_t)(x >> 8), (uint8_t)y, (uint8_t)(y >> 8) };

	if (chip.reporting) {
		say_message(TCM_REPORT_TOUCH, report, sizeof(report));
	}
}

static void
brought_up(void)
{
	CHECK(up() && chip.enables == 1 && chip.starts == 1, "%u starts: %s", chip.starts, log_text);
	CHECK(logged("part \"S3905S") && logged("app info: version") && logged("max_x 19520 max_y 43392"), "%s", log_text);
	CHECK(logged("report config is the custom ten-contact format"), "%s", log_text);
	CHECK(max_x == 19520 && max_y == 43392, "%u x %u", max_x, max_y);
	finger(3, 19520, 0);
	CHECK(polls(1) && posts == 1 && posted[0].type == DARWIN_TOUCH_DOWN && posted[0].finger == 3 && posted[0].x == 65535 && posted[0].y == 0,
	    "%u posts, at %u,%u", posts, posted[0].x, posted[0].y);
	CHECK(polls(500) && posts == 1, "held still: nothing, and no lift");
	finger(3, 0, 43392);
	CHECK(polls(1) && posts == 2 && posted[1].type == DARWIN_TOUCH_MOVE && posted[1].y == 65535, "moved");
	say_message(TCM_REPORT_TOUCH, NULL, 0);
	CHECK(polls(1) && posts == 3 && posted[2].type == DARWIN_TOUCH_UP && posted[2].finger == 3, "lifted");
	syn_power_off();
	CHECK(!supplied && !chip.running && !level(IO) && model.cfg[CS] == 0x1c4 && model.cfg[RESET] == 0x0c1, "off, and the pins as found");
	CHECK(model.elsewhere == 0 && model.drove_wrong == 0, "%u accesses elsewhere, %u pins driven unasked", model.elsewhere, model.drove_wrong);
}

/* a message of several chunks, and one whose continuation is lost */
static void
long_messages(void)
{
	uint8_t bytes[300];

	for (unsigned i = 0; i < sizeof(bytes); i++) {
		bytes[i] = (uint8_t)(i * 7 + 1);
	}
	CHECK(up(), "%s", log_text);
	for (unsigned length = 55; length <= 300; length++) {
		say_message(0x80, bytes, (uint16_t)length);
		CHECK(tcm_read_message() && msg_code == 0x80 && msg_length == length && memcmp(msg_payload, bytes, length) == 0,
		    "%u bytes: %u came", length, msg_length);
		CHECK(model.input[INT], "%u bytes: all of it read", length);
	}
	say_message(0x80, bytes, 300);
	chip.queue[chip.head % 16].length = 600;        /* (said to be longer than there is room for) */
	CHECK(!tcm_read_message() && logged("claims 600 payload bytes"), "%s", log_text);
}

/* it restarts by itself with a finger down: lifted, set up again, and it reports again */
static void
restarted(void)
{
	CHECK(up(), "%s", log_text);
	finger(1, 100, 100);
	CHECK(polls(1) && posts == 1, "%u", posts);
	start();
	CHECK(!chip.reporting && polls(1), "%s", log_text);
	CHECK(posts == 2 && posted[1].type == DARWIN_TOUCH_UP && posted[1].finger == 1, "the finger lifted: %u posts", posts);
	CHECK(chip.reporting && chip.config_length == sizeof(touch_config), "told again what to report: %s", log_text);
	finger(1, 100, 100);
	CHECK(polls(1) && posts == 3 && posted[2].type == DARWIN_TOUCH_DOWN, "and it does");
	/* over and over: given up, as a controller that cannot stay up is */
	CHECK((start(), polls(1)) && (start(), polls(1)) && (start(), !polls(1)), "%s", log_text);
}

/* unreadable for two seconds: a reset brings it back; and what was a minute ago is not counted for ever */
static void
recovered(void)
{
	CHECK(up(), "%s", log_text);
	for (unsigned round = 0; round < 10; round++) {
		unsigned starts = chip.starts;

		finger(2, 100 + round, 100);
		CHECK(polls(1) && contact[2].down, "round %u: down", round);
		chip.garbled = true;
		finger(2, 100, 200);
		for (unsigned i = 0; i < 400 && chip.starts == starts; i++) {
			if (!polls(1)) {
				CHECK(false, "round %u: given up: %s", round, log_text);
				return;
			}
		}
		CHECK(chip.starts == starts + 1 && !contact[2].down && chip.reporting, "round %u: %u starts", round, chip.starts - starts);
		CHECK(polls(8000), "round %u: a minute", round);
		finger(2, 5, 5);
		CHECK(polls(1), "round %u: after the minute", round);
		say_message(TCM_REPORT_TOUCH, NULL, 0);
		CHECK(polls(1) && trouble.recoveries == 0, "round %u: %u recoveries still counted", round, trouble.recoveries);
	}
}

static void
fails(const char *words)
{
	CHECK(!up() && logged(words), "%s", log_text);
	syn_power_off();
	CHECK(!supplied && !level(IO) && model.cfg[CS] == 0x1c4, "off, and the pins as found");
	CHECK(posts == 0, "%u posts", posts);
}

static void silent(void) { chip.silent = true; fails("no identify answer"); }
static void bootloader(void) { chip.bootloader = true; fails("bootloader mode"); }
static void refused_supply(void) { no_supply = true; fails("regulator ldob14: refused"); }

/* a controller that keeps its own format is worked with all the same */
static void
own_format(void)
{
	chip.no_config = true;
	CHECK(up() && logged("SET_TOUCH_REPORT_CONFIG refused"), "%s", log_text);
	finger(0, 9760, 21696);
	CHECK(polls(1) && posts == 1 && posted[0].x == 32767 && posted[0].y == 32767, "%u,%u", posted[0].x, posted[0].y);
}

/* touchscreen=-1: all said, nothing posted; and the run's end in the middle of it */
static void
looked_at(void)
{
	unsigned commands;

	looking_only = true;
	CHECK(up(), "%s", log_text);
	finger(4, 10, 10);
	CHECK(polls(1) && posts == 0 && logged("finger 4 DOWN"), "%u posts: %s", posts, log_text);
	commands = model.writes;
	darwin_synaptics_quiesce();
	CHECK(!supplied && posts == 0 && model.writes - commands < 40, "put away in %u writes", model.writes - commands);
	CHECK(regulator_unlocked == 1, "without RPMh's lock");
	commands = model.writes;
	CHECK(!syn_begin() && !syn_transfer(NULL, NULL, 4) && model.writes == commands, "no transfer after it");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "brought_up", brought_up }, { "long_messages", long_messages }, { "restarted", restarted }, { "recovered", recovered },
		{ "silent", silent }, { "bootloader", bootloader }, { "refused_supply", refused_supply }, { "own_format", own_format },
		{ "looked_at", looked_at },
	};

	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (argc < 2) {
			printf("%s\n", scenarios[i].name);
		} else if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-18s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	return argc < 2 ? 0 : 2;
}
