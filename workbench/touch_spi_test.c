/*
 * The touch screen on SPI whose maker is found out by asking (drivers/board/touch_spi.c, with board/synaptics_tcm.h and
 * board/novatek_ts.h): the driver compiled as it is, its transfers answered by a model of a Synaptics TouchComm
 * controller or of a Novatek NT36xxx, which holds what is written to it, checks its firmware and runs only a right one.
 * What is tested: each is told from the other and from nobody, started, and its fingers posted; what a chip that cannot
 * be used says; a chip that was reset under the driver; which firmware is sent, and where; nothing left powered.
 * The pins, supplies and clocks are board/touch_spi_bus.h, which the FT3658U's tests go through.
 *
 *   touch_spi_test SCENARIO
 */
#include <unistd.h>

#include "fakekernel.h"

extern char log_text[];

static struct { uint32_t type, finger, x, y; } posted[256];
static volatile unsigned posts;
void
darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	if (posts < 256) {
		posted[posts].type = type;
		posted[posts].finger = finger;
		posted[posts].x = x;
		posted[posts].y = y;
	}
	posts++;
}
static volatile uint32_t absent;                /* what darwin_touch_absent() was told */
void darwin_touch_absent(uint32_t feature) { absent |= feature; }

/* ---- the registers: the pins' kept, with the interrupt line and its latched edge the controller's -------------------- */

static vm_offset_t tlmm_base, vote_address, cmd_address;
static unsigned int_pin, reset_pin = ~0u;
static uint32_t pin_reg[256][4], votes;
static volatile bool line_low, edge;
static void chip_reset(void);

uint32_t
darwin_test_rd(vm_offset_t a)
{
	if (tlmm_base != 0 && a >= tlmm_base && a < tlmm_base + 0x100000) {
		unsigned pin = (unsigned)((a - tlmm_base) / 0x1000), reg = (unsigned)((a - tlmm_base) % 0x1000 / 4) & 3;

		if (pin == int_pin && reg == 1) {
			return line_low ? 0 : 1;
		}
		return pin == int_pin && reg == 3 ? edge : pin_reg[pin][reg];
	}
	return a == vote_address ? votes : 0;
}

void
darwin_test_wr(vm_offset_t a, uint32_t v)
{
	if (a == vote_address) {
		votes = v;
	} else if (tlmm_base != 0 && a >= tlmm_base && a < tlmm_base + 0x100000) {
		unsigned pin = (unsigned)((a - tlmm_base) / 0x1000), reg = (unsigned)((a - tlmm_base) % 0x1000 / 4) & 3;

		if (pin == reset_pin && reg == 1 && (v & 2) && !(pin_reg[pin][1] & 2)) {
			chip_reset();
		}
		if (pin == int_pin && reg == 3) {
			edge = false;
		}
		pin_reg[pin][reg] = v;
	}
}

vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) { return phys; }
void darwin_tl(const char *format __unused, ...) { }
void darwin_rpmh_lock(void) { }
void darwin_rpmh_unlock(void) { }

#define DARWIN_CMD_DB_H
struct cmd_db_header { uint8_t magic[4]; };
static bool darwin_cmd_db_valid(const struct cmd_db_header *db __unused) { return true; }
static uint32_t
darwin_cmd_db_address(const struct cmd_db_header *db __unused, uint32_t size __unused, const char *name)
{
	return 0x40000 + 0x100 * (uint32_t)(name[4] - '0');     /* ("ldoc2", "ldoc7") */
}
#define DARWIN_RPMH_H
#include "board/time.h"
static volatile unsigned supplies_asked, supplies_dropped;
static const char *
darwin_rpmh_send_rsc(vm_offset_t r __unused, uint32_t o __unused, const uint32_t *a __unused, const uint32_t *d, unsigned c)
{
	supplies_asked += c == 3 && d[1] == 1;
	supplies_dropped += c == 1 && d[0] == 0;
	return NULL;
}

#define DARWIN_GENI_SPI_H
#define GENI_SER_M_CLK_CFG      (se + 0x048)
#define GENI_IF_DISABLE_RO      (se + 0x064)
#define GENI_FW_REVISION_RO     (se + 0x068)
#define SE_HW_PARAM_0           (se + 0xe24)
static uint32_t rcg_rate(uint32_t a __unused, uint32_t b __unused, uint32_t c __unused) { return 0; }
static const char *geni_spi_init(uint32_t hz __unused) { return NULL; }
static bool geni_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length);
static void __attribute__((unused)) geni_recover(void) { }

/* ---- the files the loader read from the phone ------------------------------------------------------------------------ */

static struct { const char *name; const uint8_t *data; uint64_t size; } files[8];
const uint8_t *
darwin_firmware_pack_file(uint32_t index, const char **name, uint64_t *size)
{
	if (index >= 8 || files[index].name == NULL) {
		return NULL;
	}
	*name = files[index].name;
	*size = files[index].size;
	return files[index].data;
}
const uint8_t *
darwin_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out __unused)
{
	for (unsigned i = 0; strcmp(dir, "fw") == 0 && i < 8 && files[i].name != NULL; i++) {
		if (strcmp(files[i].name, name) == 0) {
			*size = files[i].size;
			return files[i].data;
		}
	}
	return NULL;
}

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define DARWIN_MMIO_TEST 1
#include "board/board.c"
#include "board/touch_spi.c"
#undef printf

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int waited_ = 0; !(cond) && waited_ < (ms); waited_ += 5) usleep(5000); } while (0)

/* ---- a Synaptics: a queue of messages, read piece by piece --------------------------------------------------------------- */

static enum { NOBODY, SYNAPTICS, NOVATEK } chip;
static pthread_mutex_t chip_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile unsigned transfers;
static uint8_t first_out[3];                    /* the first transfer's first bytes */

static struct {
	uint8_t mode, after_run;                /* what runs after a reset, and after being told to run the firmware */
	uint8_t layout[300];
	uint32_t layout_length;
	uint32_t not_ready;                     /* so many answers say the firmware still starts */
	uint8_t queue[8][600];
	uint32_t length[8], count, at;          /* (at: how much of the first has been read) */
} tcm;

static void
tcm_says(uint8_t code, const uint8_t *payload, uint32_t length)
{
	uint8_t *m = tcm.queue[tcm.count];

	if (tcm.count == 8) {
		return;
	}
	m[0] = 0xa5;
	m[1] = code;
	m[2] = (uint8_t)length;
	m[3] = (uint8_t)(length >> 8);
	if (length != 0) {
		memcpy(m + 4, payload, length);
	}
	m[4 + length] = 0x5a;
	tcm.length[tcm.count++] = 4 + length + 1;
	line_low = true;
	edge = true;
}

static void
tcm_says_who(uint8_t code, uint8_t mode)
{
	uint8_t who[24] = { 1, mode };

	memcpy(who + 2, "S3910P", 6);
	who[18] = 0x39;
	who[19] = 0x30;                         /* 12345 */
	who[22] = 0;
	who[23] = 1;
	tcm_says(code, who, sizeof(who));
}

static void
tcm_command_in(const uint8_t *tx)
{
	uint8_t app[46] = { 0 };

	switch (tx[0]) {
	case 0x02:
		tcm_says_who(1, tcm.mode);
		break;
	case 0x14:
		tcm.mode = tcm.after_run;
		tcm_says_who(0x10, tcm.mode);
		break;
	case 0x20:
		app[2] = tcm.not_ready != 0;    /* (1: starting) */
		tcm.not_ready -= tcm.not_ready != 0;
		app[32] = 10799 & 0xff;
		app[33] = 10799 >> 8;
		app[34] = 23999 & 0xff;
		app[35] = 23999 >> 8;
		app[36] = 10;
		tcm_says(1, app, sizeof(app));
		break;
	case 0x25:
		tcm_says(1, tcm.layout, tcm.layout_length);
		break;
	default:
		tcm_says(0x0e, NULL, 0);        /* not implemented */
	}
}

static void
tcm_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	memset(rx, 0x5a, length);
	if (tx[0] != 0xff) {
		tcm_command_in(tx);
		return;
	}
	rx[0] = 0xa5;
	rx[1] = 0;
	rx[2] = rx[3] = 0;
	if (tcm.count == 0) {
		return;
	}
	if (tcm.at == 0) {
		tcm.at = MIN(length, tcm.length[0]);
		memcpy(rx, tcm.queue[0], tcm.at);
	} else {
		uint32_t rest = MIN(length - 2, tcm.length[0] - tcm.at);

		rx[1] = 3;
		memcpy(rx + 2, tcm.queue[0] + tcm.at, rest);
		tcm.at += rest;
	}
	if (tcm.at + 1 >= tcm.length[0]) {      /* (a padding alone is not kept for another read) */
		tcm.at = 0;
		tcm.count--;
		memmove(tcm.queue[0], tcm.queue[1], sizeof(tcm.queue[0]) * 7);
		memmove(tcm.length, tcm.length + 1, sizeof(tcm.length[0]) * 7);
		line_low = tcm.count != 0;
	}
}

/* ---- a Novatek: its memory, its bootloader and its firmware --------------------------------------------------------------- */

static struct {
	uint8_t memory[0x40000];
	uint32_t window, restart, fast, events;
	uint8_t identity[6];
	uint32_t identity_at;
	bool bootloader, may_read, runs;
	unsigned starts, refuse;                /* firmwares started; so many more refused */
	uint32_t length_bytes;
} nt;

static uint32_t
sum_of(const uint8_t *data, uint32_t length)
{
	uint32_t sum = 0x1234;

	for (uint32_t i = 0; i < length; i++) {
		sum = sum * 31 + data[i];
	}
	return sum;
}

static uint32_t
nt_number(uint32_t at, uint32_t bytes)
{
	uint32_t value = 0;

	for (uint32_t i = 0; i < bytes; i++) {
		value |= (uint32_t)nt.memory[at + i] << (8 * i);
	}
	return value;
}

/* the bootloader told that its firmware is there: it looks for itself */
static void
nt_boot(void)
{
	uint32_t ilm = nt_number(0x3f128, 3), dlm = nt_number(0x3f12c, 3);
	uint32_t ilm_length = nt_number(0x3f118, nt.length_bytes) + 1, dlm_length = nt_number(0x3f130, nt.length_bytes) + 1;

	if (!nt.bootloader || !(nt.memory[0x3f30e] & 0x80) || nt.memory[nt.events | 0x50] != 0xae || ilm + ilm_length > 0x30000 ||
	    dlm + dlm_length > 0x30000 || sum_of(nt.memory + ilm, ilm_length) != nt_number(0x3f100, 4) ||
	    sum_of(nt.memory + dlm, dlm_length) != nt_number(0x3f104, 4)) {
		return;
	}
	if (nt.refuse != 0) {
		nt.refuse--;
		return;
	}
	nt.bootloader = false;
	nt.runs = true;
	nt.starts++;
	memset(nt.memory + nt.events, 0, 0x50);
	nt.memory[nt.events | 0x60] = 0xa3;
	static const uint8_t info[8] = { 0x21, 0xde, 18, 40, 1079 >> 8, 1079 & 0xff, 2399 >> 8, 2399 & 0xff };
	memcpy(nt.memory + (nt.events | 0x78), info, sizeof(info));
}

static void
nt_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	memset(rx, 0, length);
	if (tx[0] == 0xff) {
		nt.window = length >= 3 ? (uint32_t)tx[1] << 15 | (uint32_t)tx[2] << 7 : nt.window;
		return;
	}
	uint32_t at = nt.window | (tx[0] & 0x7f);

	if (tx[0] & 0x80) {
		for (uint32_t i = 1; i < length && at + i - 1 < sizeof(nt.memory); i++) {
			uint32_t a = at + i - 1;

			nt.memory[a] = tx[i];
			if (a == nt.restart && tx[i] == 0x69) {
				nt.bootloader = true;
				nt.may_read = nt.runs = false;
			} else if (a == nt.fast && tx[i] == 0) {
				nt.may_read = true;
			} else if (a == 0x3f10d && tx[i] == 1) {
				nt_boot();
			}
		}
		return;
	}
	for (uint32_t i = 2; i < length && at + i - 2 < sizeof(nt.memory); i++) {
		uint32_t a = at + i - 2;

		rx[i] = !nt.may_read ? 0xff : nt.bootloader && a >= nt.identity_at && a < nt.identity_at + 6 ?
		    nt.identity[a - nt.identity_at] : nt.memory[a];
	}
}

static bool
geni_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	pthread_mutex_lock(&chip_lock);
	if (transfers++ == 0) {
		memcpy(first_out, tx, 3);
	}
	if (chip == SYNAPTICS) {
		tcm_transfer(tx, rx, length);
	} else if (chip == NOVATEK) {
		nt_transfer(tx, rx, length);
	} else {
		memset(rx, 0xff, length);
	}
	pthread_mutex_unlock(&chip_lock);
	return true;
}

static void
chip_reset(void)
{
	pthread_mutex_lock(&chip_lock);
	if (chip == SYNAPTICS) {
		tcm.count = tcm.at = 0;
		tcm_says_who(0x10, tcm.mode);
	}
	pthread_mutex_unlock(&chip_lock);
}

/* a firmware file as the vendor partition has them: program, data, one more part and one overlay, `kind' in its bytes */
static uint8_t *
firmware(uint8_t kind, uint64_t *size)
{
	static const struct { uint32_t from, to, length; } part[4] = {
		{ 0x40, 0x00100, 0x2fff }, { 0x3040, 0x24000, 0x0fff }, { 0x4040, 0x10040, 0x07ff }, { 0x4840, 0x18000, 0x00ff },
	};
	uint8_t *file = calloc(1, *size = 0x6000);
	uint32_t *word = (uint32_t *)file;

	for (uint32_t i = 0x40; i < 0x6000; i++) {
		file[i] = (uint8_t)(i * 7 + (i >> 8) + kind);
	}
	uint32_t *overlay = (uint32_t *)(file + part[1].from);

	overlay[0] = part[3].to;
	overlay[1] = part[3].length;
	overlay[2] = part[3].from;
	overlay[3] = 0;
	for (unsigned i = 0; i < 2; i++) {
		word[3 * i] = part[i].from;
		word[3 * i + 1] = part[i].to;
		word[3 * i + 2] = part[i].length;
		word[6 + i] = sum_of(file + part[i].from, part[i].length + 1);
	}
	file[0x28] = 0x11;                      /* one overlay */
	word[12] = part[2].to;
	word[13] = part[2].length;
	word[14] = part[2].from;
	return file;
}

/* ---- a phone and the driver started on it ------------------------------------------------------------------------------ */

static void
phone(const char *name, int which)
{
	const struct darwin_board *b;

	board = name;
	boot_args = "touchscreen=1";
	chip = which;
	b = darwin_board();
	tlmm_base = b->pins.tlmm;
	int_pin = b->touch.interrupt;
	reset_pin = (unsigned)b->touch.reset;
	vote_address = b->clocks.gcc + b->touch.vote_register;
	cmd_address = b->clocks.gcc + b->touch.se_clock + 4;
	/* S3910's layout: for each active object its number, class, x, y, z, widths; everything in whole bytes but the first */
	static const uint8_t layout[] = { 1, 6, 4, 7, 4, 8, 16, 9, 16, 10, 8, 11, 8, 12, 8, 3, 0 };
	memcpy(tcm.layout, layout, sizeof(layout));
	tcm.layout_length = sizeof(layout);
	tcm.mode = tcm.after_run = 1;
	nt.restart = b->touch.novatek_register[0] ? b->touch.novatek_register[0] : 0x3f0fe;
	nt.fast = b->touch.novatek_register[1] ? b->touch.novatek_register[1] : 0x3f310;
	nt.events = 0x22d00;
	nt.length_bytes = 3;
	nt.identity_at = 0x1f64e;
	memcpy(nt.identity, "\x0a\xff\xff\x75\x66\x03", 6);
	nt.runs = true;                         /* (the firmware Android left, with nothing to say) */
}

static void
start(void)
{
	darwin_touch_spi_init();
	WAIT_FOR(logged("touch screen ready") || logged("cannot be used") || logged("neither a Synaptics"), 15000);
	usleep(20000);
}

static int
posted_of(uint32_t type, int from)
{
	for (unsigned i = (unsigned)from; i < posts && i < 256; i++) {
		if (posted[i].type == type) {
			return (int)i;
		}
	}
	return -1;
}

/* a Synaptics' report of so many fingers by its usual layout, the first at x, y, the others 100 further each */
static void
tcm_fingers(unsigned count, uint32_t x, uint32_t y)
{
	uint8_t report[80];

	for (unsigned i = 0; i < count; i++) {
		uint8_t *at = report + 8 * i;

		at[0] = (uint8_t)(i | 1 << 4);
		at[1] = (uint8_t)(x + 100 * i);
		at[2] = (uint8_t)((x + 100 * i) >> 8);
		at[3] = (uint8_t)(y + 100 * i);
		at[4] = (uint8_t)((y + 100 * i) >> 8);
		at[5] = at[6] = at[7] = 9;
	}
	pthread_mutex_lock(&chip_lock);
	tcm_says(0x11, report, 8 * count);
	pthread_mutex_unlock(&chip_lock);
}

/* a Novatek's report: finger 1 at x, y; state 0: none */
static void
nt_finger(uint8_t state, uint32_t x, uint32_t y)
{
	pthread_mutex_lock(&chip_lock);
	memset(nt.memory + nt.events, 0, 60);
	if (state != 0) {
		uint8_t *at = nt.memory + nt.events;

		at[0] = (uint8_t)(1 << 3 | state);
		at[1] = (uint8_t)(x >> 4);
		at[2] = (uint8_t)(y >> 4);
		at[3] = (uint8_t)(x << 4 | (y & 0xf));
	}
	edge = true;
	pthread_mutex_unlock(&chip_lock);
}

static void
powered_off(void)
{
	CHECK(votes == 0, "the engine's clocks not voted for any more: %#x", votes);
	CHECK(supplies_dropped == supplies_asked, "%u supplies asked for, %u given back", supplies_asked, supplies_dropped);
	CHECK(logged("powered off"), "and said: %s", log_text);
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

static void
synaptics_found(void)
{
	int down, up;

	phone("phone-cmd", SYNAPTICS);
	start();
	CHECK(logged("Synaptics S3910P, firmware 12345") && logged("Synaptics touch screen ready, 10799 x 23999"), "found: %s", log_text);
	CHECK(posts == 0 && absent == 0, "nothing posted yet");
	tcm_fingers(2, 5400, 12000);
	WAIT_FOR(posts >= 2, 2000);
	down = posted_of(DARWIN_TOUCH_DOWN, 0);
	CHECK(down == 0 && posted[0].finger == 0 && posted[0].x == 5400u * 65535 / 10799 && posted[0].y == 12000ull * 65535 / 23999,
	    "the first finger down where it is: %u at %u, %u", posted[0].finger, posted[0].x, posted[0].y);
	CHECK(posted[1].type == DARWIN_TOUCH_DOWN && posted[1].finger == 1, "and the second");
	tcm_fingers(1, 5500, 12000);
	WAIT_FOR(posts >= 4, 2000);
	CHECK(posted_of(DARWIN_TOUCH_MOVE, 2) >= 0 && (up = posted_of(DARWIN_TOUCH_UP, 2)) >= 0 && posted[up].finger == 1,
	    "one moved, the other lifted");
	/* held still, the controller has nothing to say: the finger stays down */
	usleep(500000);
	CHECK(posts == 4, "a finger at rest is not lifted: %u posts", posts);
	tcm_fingers(0, 0, 0);
	WAIT_FOR(posts >= 5, 2000);
	CHECK(posts == 5 && posted[4].type == DARWIN_TOUCH_UP && posted[4].finger == 0, "lifted by a report of none");
}

/* ten fingers and a long layout: messages longer than the first read, and one whose rest is the padding alone */
static void
synaptics_long_messages(void)
{
	phone("phone-cmd", SYNAPTICS);
	/* (the layout behind gestures' fields, a hundred steps that say nothing of fingers) */
	uint8_t usual[17];
	memcpy(usual, tcm.layout, 17);
	for (unsigned i = 0; i < 50; i++) {
		tcm.layout[2 * i] = 17;         /* the frame rate, 8 bits of it */
		tcm.layout[2 * i + 1] = 8;
	}
	memcpy(tcm.layout + 100, usual, 17);
	tcm.layout_length = 117;
	start();
	CHECK(logged("Synaptics touch screen ready"), "found: %s", log_text);
	uint8_t report[50 + 80] = { 0 };
	for (unsigned i = 0; i < 10; i++) {
		report[50 + 8 * i] = (uint8_t)((9 - i) | 1 << 4);
		report[51 + 8 * i] = (uint8_t)(10 * i);
		report[53 + 8 * i] = 7;
	}
	pthread_mutex_lock(&chip_lock);
	tcm_says(0x11, report, sizeof(report));
	pthread_mutex_unlock(&chip_lock);
	WAIT_FOR(posts >= 10, 2000);
	CHECK(posts == 10 && posted[9].finger == 9 && posted[9].x == 0 && posted[0].x == 90u * 65535 / 10799, "ten fingers: %u posts", posts);
	/* 59 bytes: header, payload are the first read's 63, with the padding 64; 60: the padding alone is left */
	for (unsigned length = 58; length <= 62; length++) {
		memset(report, 0, sizeof(report));
		report[length - 1] = (uint8_t)length;
		unsigned before = seen.bad, polled = seen.polls;
		pthread_mutex_lock(&chip_lock);
		tcm_says(0x1b, report, length); /* (a status report, passed over) */
		pthread_mutex_unlock(&chip_lock);
		WAIT_FOR(tcm.count == 0 && seen.polls > polled + 1, 2000);
		CHECK(seen.bad == before && tcm.count == 0 && tcm_payload[length - 1] == length, "a message of %u bytes is read whole", length);
	}
	CHECK(posts == 10, "and changes no finger");
}

static void
synaptics_slow_to_start(void)
{
	phone("phone-cmd", SYNAPTICS);
	tcm.mode = 0x0b;                        /* its bootloader, until told to run the firmware */
	tcm.not_ready = 3;
	start();
	CHECK(logged("mode 0xb") && logged("Synaptics touch screen ready"), "started from its bootloader: %s", log_text);
}

static void
synaptics_without_firmware(void)
{
	phone("phone-cmd", SYNAPTICS);
	tcm.mode = 0x02;
	start();
	CHECK(logged("waits for its firmware") && logged("there and cannot be used"), "said: %s", log_text);
	CHECK(absent == 0, "no other driver is sent for: the controller is there");
	CHECK(pin_reg[reset_pin][1] & 2, "such a chip draws the picture as well: out of reset");
	powered_off();
}

/* the controller reset itself: its fingers lifted, its layout asked for again */
static void
synaptics_resets(void)
{
	phone("phone-cmd", SYNAPTICS);
	start();
	tcm_fingers(1, 100, 100);
	WAIT_FOR(posts >= 1, 2000);
	pthread_mutex_lock(&chip_lock);
	tcm_says_who(0x10, 1);
	pthread_mutex_unlock(&chip_lock);
	WAIT_FOR(logged("started again"), 4000);
	CHECK(posts == 2 && posted[1].type == DARWIN_TOUCH_UP, "lifted: %u posts", posts);
	CHECK(logged("Synaptics: started again (1 of 3)"), "started again: %s", log_text);
	tcm_fingers(1, 200, 100);
	WAIT_FOR(posts >= 3, 2000);
	CHECK(posts == 3 && posted[2].type == DARWIN_TOUCH_DOWN, "and reports again");
}

static void
novatek_found(void)
{
	uint64_t size;

	phone("phone-spi", NOVATEK);            /* (no reset, no supply, its registers elsewhere) */
	files[0].name = "a660_sqe.fw";
	files[0].data = (const uint8_t *)"not one";
	files[0].size = 7;
	files[1].name = "novatek_nt36675_x3_mp01.bin";
	files[1].data = firmware(99, &size);
	files[1].size = size;
	files[2].name = "novatek_nt36523_other_fw.bin";
	files[2].data = firmware(98, &size);
	files[2].size = size;
	files[3].name = "novatek_nt36675_x3_fw01.bin";
	files[3].data = firmware(5, &size);
	files[3].size = size;
	files[4].name = "nt36675_fw_copy.bin";  /* (the same file again) */
	files[4].data = files[3].data;
	files[4].size = size;
	start();
	CHECK(logged("Novatek NT36675 (0a ff ff 75 66 03)") && logged("firmware novatek_nt36675_x3_fw01.bin, 24576 bytes in 4 parts") &&
	    logged("firmware version 0x21 runs") && logged("Novatek touch screen ready, 1079 x 2399"), "found: %s", log_text);
	CHECK(nt.starts == 1, "started once");
	const uint8_t *file = files[3].data;
	CHECK(memcmp(nt.memory + 0x100, file + 0x40, 0x3000) == 0 && memcmp(nt.memory + 0x24000, file + 0x3040, 0x1000) == 0 &&
	    memcmp(nt.memory + 0x10040, file + 0x4040, 0x800) == 0 && memcmp(nt.memory + 0x18000, file + 0x4840, 0x100) == 0,
	    "every part where it belongs");
	nt_finger(1, 540, 1207);
	WAIT_FOR(posts >= 1, 2000);
	CHECK(posts == 1 && posted[0].type == DARWIN_TOUCH_DOWN && posted[0].finger == 0 && posted[0].x == 540u * 65535 / 1079 &&
	    posted[0].y == 1207u * 65535 / 2399, "a finger down: %u at %u, %u", posted[0].type, posted[0].x, posted[0].y);
	nt_finger(2, 541, 1200);
	WAIT_FOR(posts >= 2, 2000);
	CHECK(posts == 2 && posted[1].type == DARWIN_TOUCH_MOVE, "moved");
	nt_finger(0, 0, 0);
	WAIT_FOR(posts >= 3, 2000);
	CHECK(posts == 3 && posted[2].type == DARWIN_TOUCH_UP, "lifted");
}

/* the other chips: the NT36672A's two-byte lengths, the NT36523's events elsewhere, an identity in the second place */
static void
novatek_others(void)
{
	uint64_t size;

	phone("phone-spi", NOVATEK);
	files[0].name = "novatek_ts_fw.bin";    /* (names no chip: taken where no name does) */
	files[0].data = firmware(1, &size);
	files[0].size = size;
	files[1].name = "novatek_nt36672c_x_fw.bin";    /* (another chip's) */
	files[1].data = firmware(2, &size);
	files[1].size = size;
	nt.events = 0x21c00;
	nt.length_bytes = 2;
	memcpy(nt.identity, "\x0b\x00\x00\x72\x66\x03", 6);
	start();
	CHECK(logged("Novatek NT36672A") && logged("firmware novatek_ts_fw.bin") && logged("Novatek touch screen ready"), "found: %s", log_text);
}

/* a file that gives the chip's number without its letter comes before one that names no chip */
static void
novatek_number_alone(void)
{
	uint64_t size;

	phone("phone-spi", NOVATEK);
	files[0].name = "novatek_ts_fw.bin";
	files[0].data = firmware(1, &size);
	files[0].size = size;
	files[1].name = "nt36672_panel_fw.bin";
	files[1].data = firmware(2, &size);
	files[1].size = size;
	nt.events = 0x21c00;
	nt.length_bytes = 2;
	memcpy(nt.identity, "\x0b\x00\x00\x72\x66\x03", 6);
	start();
	CHECK(logged("firmware nt36672_panel_fw.bin") && logged("Novatek touch screen ready"), "found: %s", log_text);
}

static void
novatek_second_place(void)
{
	uint64_t size;

	phone("phone-spi", NOVATEK);
	boot_args = "touchscreen=1 touch_maker=nvt";
	files[0].name = "novatek_nt36523_k81a_fw02.bin";
	files[0].data = firmware(1, &size);
	files[0].size = size;
	nt.events = 0x2fe00;
	nt.identity_at = 0x3f004;
	memcpy(nt.identity, "\x20\xff\xff\x23\x65\x03", 6);
	start();
	CHECK(logged("Novatek NT36523") && logged("Novatek touch screen ready"), "found: %s", log_text);
	CHECK(first_out[0] == 0xff && (first_out[1] != 0xff || first_out[2] != 0xff), "the maker the loader names is asked first");
}

/* two firmwares for the chip that differ: none is guessed; the person's word is taken */
static void
novatek_two_firmwares(void)
{
	uint64_t size;

	phone("phone-spi", NOVATEK);
	files[0].name = "novatek_nt36675_tianma_fw.bin";
	files[0].data = firmware(1, &size);
	files[0].size = size;
	files[1].name = "novatek_nt36675_boe_fw.bin";
	files[1].data = firmware(2, &size);
	files[1].size = size;
	start();
	CHECK(logged("novatek_nt36675_tianma_fw.bin and novatek_nt36675_boe_fw.bin could both be meant") && logged("touch_fw=NAME"),
	    "said: %s", log_text);
	CHECK(nt.starts == 0 && absent == 0, "none sent");
	powered_off();
}

static void
novatek_firmware_named(void)
{
	uint64_t size;

	novatek_two_firmwares();
	nt.starts = 0;
	log_text[0] = 0;
	boot_args = "touchscreen=1 touch_fw=novatek_nt36675_boe_fw.bin";
	(void)size;
	darwin_touch_spi_init();
	WAIT_FOR(nt.starts == 1, 5000);
	CHECK(nt.starts == 1 && memcmp(nt.memory + 0x100, files[1].data + 0x40, 0x3000) == 0, "the one named: %u", nt.starts);
}

static void
novatek_no_firmware(void)
{
	phone("phone-spi", NOVATEK);
	start();
	CHECK(logged("no firmware for it") && logged("there and cannot be used"), "said: %s", log_text);
	powered_off();
}

/* ... on a phone where it has a reset: it draws the picture too, and is not left in reset as another controller is */
static void
novatek_keeps_the_picture(void)
{
	phone("phone-cmd", NOVATEK);
	start();
	CHECK(logged("no firmware for it"), "said: %s", log_text);
	CHECK(pin_reg[reset_pin][1] & 2, "out of reset");
	powered_off();
}

/* the chip does not take the firmware at first; and one that never does */
static void
novatek_refuses(void)
{
	uint64_t size;

	phone("phone-spi", NOVATEK);
	files[0].name = "novatek_ts_fw.bin";
	files[0].data = firmware(1, &size);
	files[0].size = size;
	nt.refuse = 2;
	start();
	CHECK(nt.starts == 1 && logged("Novatek touch screen ready"), "at the third try: %s", log_text);
}

static void
novatek_never_starts(void)
{
	uint64_t size;
	uint8_t *file;

	phone("phone-spi", NOVATEK);
	files[0].name = "novatek_ts_fw.bin";
	files[0].data = file = firmware(1, &size);
	files[0].size = size;
	file[0x100] ^= 1;                       /* (a byte spoilt: the checksum is not the file's) */
	start();
	CHECK(nt.starts == 0 && logged("sent three times and does not start"), "said: %s", log_text);
	powered_off();
}

/* the chip loses its firmware with a finger down: lifted, sent again */
static void
novatek_loses_its_firmware(void)
{
	uint64_t size;

	phone("phone-spi", NOVATEK);
	files[0].name = "novatek_ts_fw.bin";
	files[0].data = firmware(1, &size);
	files[0].size = size;
	start();
	nt_finger(1, 10, 10);
	WAIT_FOR(posts >= 1, 2000);
	pthread_mutex_lock(&chip_lock);
	memset(nt.memory + nt.events, 0x77, 0x50);
	nt.runs = false;
	pthread_mutex_unlock(&chip_lock);
	WAIT_FOR(logged("started again"), 4000);
	CHECK(posts == 2 && posted[1].type == DARWIN_TOUCH_UP, "lifted: %u posts", posts);
	CHECK(nt.starts == 2, "its firmware sent again: %u", nt.starts);
}

/* nobody there: both asked, everything off again, and the next driver sent for */
static void
nobody(void)
{
	phone("phone-cmd", NOBODY);
	start();
	CHECK(logged("neither a Synaptics nor a Novatek controller answers"), "said: %s", log_text);
	WAIT_FOR(absent != 0, 1000);
	CHECK(absent == DARWIN_HAS_TOUCH_SPI, "the next driver sent for: %#x", absent);
	CHECK(supplies_asked == 2, "(this phone's two supplies: %u)", supplies_asked);
	powered_off();
}

static void
only_looked_at(void)
{
	phone("phone-cmd", SYNAPTICS);
	boot_args = "touchscreen=-1";
	darwin_touch_spi_init();
	WAIT_FOR(logged("nothing powered"), 2000);
	CHECK(logged("looking only") && transfers == 0 && supplies_asked == 0 && votes == 0 && absent == 0, "only looked: %s", log_text);
}

static void
run_end(void)
{
	unsigned before;

	phone("phone-cmd", SYNAPTICS);
	start();
	darwin_touch_spi_quiesce();
	before = transfers;
	usleep(200000);
	CHECK(transfers == before, "no more transfers after the run's end");
	CHECK(!(pin_reg[reset_pin][1] & 2), "held in reset");
	powered_off();
}

/* layouts of reports, by the book: a count first, every object listed, fields across bytes, and those that cannot be */
static void
layouts(void)
{
	struct touch_frame f = { 0 };
	/* a count of 8 bits, then for each active object 4 + 4 + 12 + 12 bits (the generic driver's own) */
	static const uint8_t counted[] = { 24, 8, 1, 6, 4, 7, 4, 8, 12, 9, 12, 3, 0 };
	static const uint8_t two[] = { 2, 0x10, 0x23, 0x61, 0x45, 0x13, 0x01, 0x20, 0x00 };
	/* every object in its place, with a class of 2 bits and padding to the byte */
	static const uint8_t every[] = { 2, 7, 2, 4, 8, 8, 9, 8, 3, 0 };
	static const uint8_t three[] = { 0, 1, 2, 1, 30, 40, 2, 50, 60 };

	CHECK(tcm_report(counted, sizeof(counted), two, sizeof(two), 10, 4095, 4095, &f) && f.active == 9 && f.x[0] == 0x123 && f.y[0] == 0x456 &&
	    f.x[3] == 0x001 && f.y[3] == 0x002, "two of a count: %#x, %#x %#x, %#x %#x", f.active, f.x[0], f.y[0], f.x[3], f.y[3]);
	CHECK(tcm_report(counted, sizeof(counted), (const uint8_t[]){ 0 }, 1, 10, 4095, 4095, &f) && f.active == 0, "a count of none");
	CHECK(!tcm_report(counted, sizeof(counted), two, 6, 10, 4095, 4095, &f), "a report cut off in an object it counted");
	CHECK(!tcm_report(counted, sizeof(counted), two, sizeof(two), 10, 0x100, 4095, &f), "a position off the panel");
	CHECK(tcm_report(every, sizeof(every), three, sizeof(three), 3, 255, 255, &f) && f.active == 6 && f.x[1] == 30 && f.y[2] == 60,
	    "every object listed: %#x", f.active);
	CHECK(tcm_report(every, sizeof(every), three, 6, 3, 255, 255, &f) && f.active == 2, "and those the report ends before are none");
	CHECK(!tcm_report((const uint8_t[]){ 1, 1, 8, 8, 3, 3, 0 }, 7, two, 8, 10, 4095, 4095, &f), "a loop in a loop");
	CHECK(!tcm_report((const uint8_t[]){ 1, 3, 0 }, 3, two, 8, 10, 4095, 4095, &f), "a loop that takes nothing");
	CHECK(!tcm_report((const uint8_t[]){ 1, 8, 33, 3, 0 }, 5, two, 8, 10, 4095, 4095, &f), "a field of 33 bits");
	CHECK(!tcm_report((const uint8_t[]){ 1, 8 }, 2, two, 8, 10, 4095, 4095, &f), "a layout that ends in a field");
	/* whatever a chip says, it is read to an end and within its bounds (the sanitizers look on) */
	srand(1);
	for (unsigned i = 0; i < 200000; i++) {
		uint8_t layout[24], report[40], *l = malloc(1 + i % 24), *r = malloc(1 + i % 40);

		for (unsigned k = 0; k < 24; k++) {
			layout[k] = (uint8_t)(rand() % 4 ? rand() % 26 : rand());
		}
		for (unsigned k = 0; k < 40; k++) {
			report[k] = (uint8_t)rand();
		}
		memcpy(l, layout, 1 + i % 24);
		memcpy(r, report, 1 + i % 40);
		f.active = 0;
		if (tcm_report(l, 1 + i % 24, r, 1 + i % 40, (uint32_t)rand() % 40, 4095, 4095, &f)) {
			for (unsigned k = 0; k < TOUCH_CONTACTS; k++) {
				CHECK(!(f.active >> k & 1) || (f.x[k] <= 4095 && f.y[k] <= 4095), "a finger off the panel");
			}
		}
		free(l);
		free(r);
	}
}

/* files that are no firmware, and parts that lie outside: refused, whatever their numbers */
static void
firmware_files(void)
{
	struct nvt_firmware parts;
	uint64_t size;
	uint8_t *file = firmware(3, &size), *cut;

	CHECK(nvt_firmware_read(file, size, &parts) == NULL && parts.count == 4 && parts.part[3].to == 0x18000, "a right one: %u parts", parts.count);
	CHECK(nvt_firmware_read(file, 100, &parts) != NULL, "too short");
	cut = malloc(0x4100);
	memcpy(cut, file, 0x4100);
	CHECK(nvt_firmware_read(cut, 0x4100, &parts) != NULL, "cut off in its third part");
	srand(2);
	for (unsigned i = 0; i < 100000; i++) {
		uint32_t *word = (uint32_t *)cut;

		memcpy(cut, file, 0x40);
		for (unsigned k = 0; k < 3; k++) {
			unsigned at = (unsigned)rand() % 16;

			word[at] = rand() % 2 ? (uint32_t)rand() * 3 : (uint32_t)rand() % 0x5000;
		}
		if (nvt_firmware_read(cut, 0x4100, &parts) == NULL) {
			for (unsigned k = 0; k < parts.count; k++) {
				CHECK((uint64_t)parts.part[k].from + parts.part[k].length + 1 <= 0x4100, "a part outside the file");
			}
		}
	}
	free(cut);
	free(file);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "synaptics_found", synaptics_found }, { "synaptics_long_messages", synaptics_long_messages },
		{ "synaptics_slow_to_start", synaptics_slow_to_start }, { "synaptics_without_firmware", synaptics_without_firmware },
		{ "synaptics_resets", synaptics_resets }, { "novatek_found", novatek_found }, { "novatek_others", novatek_others },
		{ "novatek_second_place", novatek_second_place }, { "novatek_number_alone", novatek_number_alone }, { "novatek_two_firmwares", novatek_two_firmwares },
		{ "novatek_firmware_named", novatek_firmware_named }, { "novatek_no_firmware", novatek_no_firmware },
		{ "novatek_keeps_the_picture", novatek_keeps_the_picture },
		{ "novatek_refuses", novatek_refuses }, { "novatek_never_starts", novatek_never_starts },
		{ "novatek_loses_its_firmware", novatek_loses_its_firmware }, { "nobody", nobody }, { "only_looked_at", only_looked_at },
		{ "run_end", run_end }, { "layouts", layouts }, { "firmware_files", firmware_files },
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
			printf("touch_spi_test %s: %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures != 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
