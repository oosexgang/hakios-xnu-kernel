/*
 * The Synaptics TouchComm v1 bit-bang SPI touch driver (drivers/board/synaptics.c), compiled as it is,
 * against a model of the SoC's pins (tlmm_model.h) with a fake TouchComm SPI device attached to the
 * board's bus/reset/attention/avdd pins and a stand-in for RPMh and its command database.
 *
 *   touch_synaptics_test SCENARIO      one scenario a process: the driver keeps its state in statics
 */
#include <unistd.h>

#include "fakekernel.h"
#include "tlmm_model.h"

extern char log_text[];

/* ---- what the driver posts ----------------------------------------------------------------------------------------- */

static struct post { uint32_t type, finger, x, y; } posted[256];
static volatile unsigned posts;
static pthread_mutex_t post_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile bool in_quiesce;
static volatile unsigned posts_in_quiesce;

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	pthread_mutex_lock(&post_lock);
	if (posts < 256) {
		posted[posts] = (struct post){ type, finger, x, y };
	}
	posts++;
	posts_in_quiesce += in_quiesce;
	pthread_mutex_unlock(&post_lock);
}

/* ---- RPMh and its command database, in place of board/cmd_db.h and board/rpmh.h ------------------------------------- */

static volatile unsigned locks, locks_in_quiesce;
void hakios_rpmh_lock(void) { locks++; locks_in_quiesce += in_quiesce; }
void hakios_rpmh_unlock(void) { }

#define HAKIOS_CMD_DB_H
struct cmd_db_header { uint8_t magic[4]; };
static bool hakios_cmd_db_valid(const struct cmd_db_header *db __unused) { return true; }
static uint32_t
hakios_cmd_db_address(const struct cmd_db_header *db __unused, uint32_t s __unused, const char *n)
{
	return strcmp(n, "ldob12") == 0 ? 0x40c00 : strcmp(n, "ldob1") == 0 ? 0x40100 : 0;
}

#define IO_SUPPLY 0x40c00
static struct { uint32_t address, value; } asked[64];
static unsigned asks;
static bool io_on;

#define HAKIOS_RPMH_H
static void chip_power_update(void);

static const char *
hakios_rpmh_send_rsc(vm_offset_t r __unused, uint32_t o __unused, const uint32_t *a, const uint32_t *d, unsigned c)
{
	for (unsigned i = 0; i < c; i++) {
		if (asks < 64) {
			asked[asks].address = a[i];
			asked[asks].value = d[i];
		}
		asks++;
		if (a[i] == IO_SUPPLY + 4) {
			io_on = d[i] != 0;
		}
	}
	chip_power_update();
	return NULL;
}

static uint8_t fake_cmd_db[64] = { 'C', 'D', 'B', '0' };
static unsigned mappings;

/* ---- Fake TouchComm v1 SPI slave ----------------------------------------------------------------------------------- */

static unsigned miso_pin = 48, mosi_pin = 49, clk_pin = 50, cs_pin = 51, reset_pin = 161, attn_pin = 162;
static int avdd_pin = 164;

static bool chip_running;
static volatile bool silent;
static uint8_t initial_mode = 0x01;
static uint8_t chip_mode = 0x01;
static bool use_super_res;
static unsigned cfg_max_x = 1439, cfg_max_y = 3199;
static volatile unsigned commands_seen, enabled_reports, reports_sent;

#define QCAP 16
static struct { uint8_t data[256]; uint32_t len; } msgq[QCAP];
static unsigned q_head, q_tail;
static uint8_t cur_tx[256];
static uint32_t cur_tx_len, cur_tx_pos;
static bool sending_continued;
static uint8_t rx_buf[256];
static uint32_t xfer_pos;
static uint8_t bit_in, bit_out, bit_count;
static bool prev_cs = true, prev_clk = false;
static uint8_t hdr2[2];
static pthread_mutex_t chip_lock = PTHREAD_MUTEX_INITIALIZER;

static void
update_attn_locked(void)
{
	model.input[attn_pin] = !chip_running || silent || (q_head == q_tail && cur_tx_len == 0);
}

static void
enqueue_msg_locked(uint8_t code, const uint8_t *payload, uint16_t len)
{
	unsigned next = (q_tail + 1) % QCAP;

	if (next == q_head || len > 240) {
		return;
	}
	uint8_t *m = msgq[q_tail].data;
	m[0] = 0xa5;
	m[1] = code;
	m[2] = (uint8_t)(len & 0xff);
	m[3] = (uint8_t)(len >> 8);
	if (len && payload) {
		memcpy(m + 4, payload, len);
	}
	m[4 + len] = 0x5a;
	msgq[q_tail].len = 5u + len;
	q_tail = next;
	update_attn_locked();
}

static void
enqueue_identify_locked(void)
{
	uint8_t p[24] = { 0 };

	p[0] = 1;               /* TouchComm v1 */
	p[1] = chip_mode;
	memcpy(p + 2, "s3910p-test", 11);
	p[18] = 0x39; p[19] = 0x30;     /* build 0x3039 = 12345 */
	p[22] = 0x00; p[23] = 0x01;     /* max write 256 */
	enqueue_msg_locked(0x10, p, sizeof(p));
}

static void
enqueue_app_info_locked(void)
{
	uint8_t a[44] = { 0 };

	a[0] = 1;
	a[2] = 0;                       /* status = OK */
	a[12] = 64;                     /* max touch report config size */
	a[14] = 64;                     /* max touch report size */
	memcpy(a + 16, "SHENNONG_SYNA01", 15);
	a[32] = (uint8_t)(cfg_max_x & 0xff);
	a[33] = (uint8_t)(cfg_max_x >> 8);
	a[34] = (uint8_t)(cfg_max_y & 0xff);
	a[35] = (uint8_t)(cfg_max_y >> 8);
	a[36] = 10;                     /* max_objects */
	a[40] = 16; a[42] = 36;
	enqueue_msg_locked(0x01, a, sizeof(a));
}

static void
enqueue_report_config_locked(void)
{
	uint8_t xbits = use_super_res ? 20 : 16;
	uint8_t ybits = use_super_res ? 20 : 16;
	const uint8_t cfg[] = {
		0x18, 8,                /* TOUCH_NUM_OF_ACTIVE_OBJECTS */
		0x01,                   /* TOUCH_FOREACH_ACTIVE_OBJECT */
		0x06, 8,                /* TOUCH_OBJECT_N_INDEX */
		0x07, 8,                /* TOUCH_OBJECT_N_CLASSIFICATION */
		0x08, xbits,            /* TOUCH_OBJECT_N_X_POSITION */
		0x09, ybits,            /* TOUCH_OBJECT_N_Y_POSITION */
		0x04,                   /* TOUCH_PAD_TO_NEXT_BYTE */
		0x03,                   /* TOUCH_FOREACH_END */
		0x00,                   /* TOUCH_END */
	};
	enqueue_msg_locked(0x01, cfg, sizeof(cfg));
}

static void
handle_command_locked(const uint8_t *cmd, uint32_t len)
{
	if (len < 3) {
		return;
	}
	uint8_t op = cmd[0];
	commands_seen++;
	switch (op) {
	case 0x02: /* CMD_IDENTIFY */
		enqueue_identify_locked();
		break;
	case 0x04: /* CMD_RESET */
		chip_mode = initial_mode;
		enqueue_identify_locked();
		break;
	case 0x05: /* CMD_ENABLE_REPORT */
		if (len >= 4) {
			enabled_reports |= 1u << (cmd[3] & 31);
		}
		enqueue_msg_locked(0x01, NULL, 0);
		break;
	case 0x06: /* CMD_DISABLE_REPORT */
		enqueue_msg_locked(0x01, NULL, 0);
		break;
	case 0x10: /* CMD_GET_BOOT_INFO */ {
		uint8_t bi[8] = { 0, 0x00 };
		enqueue_msg_locked(0x01, bi, sizeof(bi));
		break;
	}
	case 0x14: /* CMD_RUN_APPLICATION */
		chip_mode = 0x01;
		enqueue_identify_locked();
		break;
	case 0x20: /* CMD_GET_APP_INFO */
		enqueue_app_info_locked();
		break;
	case 0x25: /* CMD_GET_TOUCH_REPORT_CONFIG */
		enqueue_report_config_locked();
		break;
	default:
		enqueue_msg_locked(0x0f, NULL, 0);
		break;
	}
}

static uint8_t
peek_tx_byte_locked(void)
{
	if (!chip_running || silent) {
		return 0xff;
	}
	if (sending_continued) {
		if (xfer_pos < 2) {
			return hdr2[xfer_pos];
		}
		return cur_tx_pos < cur_tx_len ? cur_tx[cur_tx_pos] : 0x5a;
	}
	if (cur_tx_len == 0 && q_head != q_tail && xfer_pos == 0) {
		memcpy(cur_tx, msgq[q_head].data, msgq[q_head].len);
		cur_tx_len = msgq[q_head].len;
		cur_tx_pos = 0;
		q_head = (q_head + 1) % QCAP;
	}
	if (cur_tx_len > 0 && cur_tx_pos < cur_tx_len) {
		return cur_tx[cur_tx_pos];
	}
	if (xfer_pos < 4) {
		static const uint8_t idle[4] = { 0xa5, 0x00, 0x00, 0x00 };
		return idle[xfer_pos];
	}
	return 0x5a;
}

static void
consume_tx_byte_locked(void)
{
	if (!chip_running || silent) {
		return;
	}
	if (sending_continued && xfer_pos < 2) {
		return;
	}
	if (cur_tx_len > 0 && cur_tx_pos < cur_tx_len) {
		cur_tx_pos++;
		if (cur_tx_pos >= cur_tx_len) {
			cur_tx_len = 0;
			sending_continued = false;
			update_attn_locked();
		}
	}
}

static bool
pin_high_out(unsigned pin)
{
	if (model.cfg[pin] & (1u << 9)) {
		return (model.io[pin] & 2) != 0;
	}
	return (model.cfg[pin] & 3) == 3;
}

static void
chip_power_update(void)
{
	pthread_mutex_lock(&chip_lock);
	bool on = io_on && (avdd_pin < 0 || pin_high_out((unsigned)avdd_pin)) && pin_high_out(reset_pin);
	if (on && !chip_running) {
		chip_running = true;
		q_head = q_tail = 0;
		cur_tx_len = cur_tx_pos = 0;
		sending_continued = false;
		chip_mode = initial_mode;
		enqueue_identify_locked();
	} else if (!on) {
		chip_running = false;
		q_head = q_tail = 0;
		cur_tx_len = cur_tx_pos = 0;
		sending_continued = false;
		update_attn_locked();
	}
	pthread_mutex_unlock(&chip_lock);
}

static void
spi_pins_changed(void)
{
	chip_power_update();
	pthread_mutex_lock(&chip_lock);
	bool cs = pin_high_out(cs_pin);
	bool clk = pin_high_out(clk_pin);
	if (prev_cs && !cs) {
		xfer_pos = 0;
		bit_count = 0;
		bit_in = 0;
		if (cur_tx_len > 0 && cur_tx_pos < cur_tx_len) {
			sending_continued = true;
			hdr2[0] = 0xa5;
			hdr2[1] = 0x03;
		} else {
			sending_continued = false;
		}
		bit_out = peek_tx_byte_locked();
		model.input[miso_pin] = (bit_out >> 7) & 1;
	} else if (!cs && !prev_clk && clk) {
		bool mosi = (model.io[mosi_pin] & 2) != 0;
		bit_in = (uint8_t)((bit_in << 1) | (mosi ? 1 : 0));
	} else if (!cs && prev_clk && !clk) {
		bit_count++;
		if (bit_count == 8) {
			if (xfer_pos < sizeof(rx_buf)) {
				rx_buf[xfer_pos] = bit_in;
			}
			consume_tx_byte_locked();
			xfer_pos++;
			bit_count = 0;
			bit_in = 0;
			bit_out = peek_tx_byte_locked();
		}
		model.input[miso_pin] = (bit_out >> (7 - bit_count)) & 1;
	} else if (!prev_cs && cs) {
		if (chip_running && !silent && xfer_pos >= 3 && rx_buf[0] != 0xff) {
			handle_command_locked(rx_buf, xfer_pos);
		}
		if (cur_tx_pos >= cur_tx_len) {
			cur_tx_len = 0;
			sending_continued = false;
		}
		update_attn_locked();
	}
	prev_cs = cs;
	prev_clk = clk;
	pthread_mutex_unlock(&chip_lock);
}

/* ---- TLMM test hooks + optional thread freeze point --------------------------------------------------------------- */

static pthread_t scenario_thread;
static bool (*volatile stop_after)(vm_offset_t address);
static volatile bool stopped;

uint32_t
hakios_test_rd(vm_offset_t address)
{
	return tlmm_model_rd(address);
}

void
hakios_test_wr(vm_offset_t address, uint32_t value)
{
	tlmm_model_wr(address, value);
	if (stop_after != NULL && !pthread_equal(pthread_self(), scenario_thread) && stop_after(address)) {
		stopped = true;
		for (;;) {
			usleep(100000);
		}
	}
}

#pragma GCC diagnostic ignored "-Wformat"
#define KERNEL 1
#define HAKIOS_MMIO_TEST 1
#include "board/board.c"
vm_offset_t ml_io_map(vm_offset_t phys, vm_size_t size __unused) { mappings++; return phys; }
vm_offset_t ml_io_map_wcomb(vm_offset_t phys, vm_size_t size __unused) {
	mappings++;
	return phys == hakios_board()->rpmh.cmd_db ? (vm_offset_t)(uintptr_t)fake_cmd_db : phys;
}
#include "board/synaptics.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)
#define WAIT_FOR(cond, ms) do { for (int w_ = 0; !(cond) && w_ < (ms); w_ += 2) usleep(2000); } while (0)

static uint32_t cfg_found[PINS], io_found[PINS];

static void
setup_phone(const char *name, bool left_running)
{
	const struct hakios_board *b;

	board = name;
	fake_delay_divisor = 20;
	b = hakios_board();
	tlmm_model_at(b->pins.tlmm);
	if (b->touch_spi.miso != b->touch_spi.mosi) {
		miso_pin = b->touch_spi.miso;
		mosi_pin = b->touch_spi.mosi;
		clk_pin = b->touch_spi.clock;
		cs_pin = b->touch_spi.chip_select;
		reset_pin = b->touch_spi.reset;
		attn_pin = b->touch_spi.interrupt;
		avdd_pin = b->touch_spi.analog_enable;
	}
	model.cfg[miso_pin] = (1u << 2) | 1u;
	model.cfg[mosi_pin] = (1u << 2) | 3u;
	model.cfg[clk_pin] = (1u << 2);
	model.cfg[cs_pin] = (1u << 9) | (2u << 6);
	model.io[cs_pin] = 2;
	model.wanted[cs_pin] = 1;
	model.cfg[attn_pin] = 1u;
	model.cfg[reset_pin] = (1u << 9) | (2u << 6);
	model.io[reset_pin] = left_running ? 2 : 0;
	model.wanted[reset_pin] = left_running;
	if (avdd_pin >= 0) {
		model.cfg[avdd_pin] = left_running ? (1u << 9) : 1u;
		model.io[avdd_pin] = left_running ? 2 : 0;
		model.wanted[avdd_pin] = left_running;
	}
	io_on = left_running || b->touch_spi.io_supply == NULL;
	memcpy(cfg_found, model.cfg, sizeof(cfg_found));
	memcpy(io_found, model.io, sizeof(io_found));
	prev_cs = pin_high_out(cs_pin);
	prev_clk = pin_high_out(clk_pin);
	model.after_write = spi_pins_changed;
	chip_power_update();
}

static void
pins_as_found(const char *when)
{
	unsigned list[7] = { miso_pin, mosi_pin, clk_pin, cs_pin, reset_pin, attn_pin, (unsigned)avdd_pin };
	unsigned count = avdd_pin >= 0 ? 7 : 6;

	for (unsigned i = 0; i < count; i++) {
		unsigned p = list[i];
		CHECK(model.cfg[p] == cfg_found[p], "%s: gpio%u cfg %#x != %#x", when, p, model.cfg[p], cfg_found[p]);
		CHECK((model.io[p] & 2) == (io_found[p] & 2), "%s: gpio%u out %#x != %#x", when, p, model.io[p], io_found[p]);
	}
}

static void
put_bits(uint8_t *buf, uint32_t *bit, uint32_t val, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++) {
		if ((val >> i) & 1) {
			buf[*bit / 8] |= (uint8_t)(1u << (*bit % 8));
		}
		(*bit)++;
	}
}

struct touch_obj { uint8_t id, cls; uint32_t x, y; };

static void
stage_touch_report(const struct touch_obj *objs, unsigned count)
{
	uint8_t buf[128] = { 0 };
	uint32_t bit = 0;
	uint32_t xb = use_super_res ? 20 : 16, yb = use_super_res ? 20 : 16;

	put_bits(buf, &bit, count, 8);
	for (unsigned i = 0; i < count; i++) {
		put_bits(buf, &bit, objs[i].id, 8);
		put_bits(buf, &bit, objs[i].cls, 8);
		put_bits(buf, &bit, objs[i].x, xb);
		put_bits(buf, &bit, objs[i].y, yb);
		bit = (bit + 7) & ~7u;
	}
	pthread_mutex_lock(&chip_lock);
	enqueue_msg_locked(0x11, buf, (uint16_t)(bit / 8));
	reports_sent++;
	pthread_mutex_unlock(&chip_lock);
}

static void
quiesce(void)
{
	in_quiesce = true;
	hakios_synaptics_quiesce();
	in_quiesce = false;
}

/* ---- Scenarios ----------------------------------------------------------------------------------------------------- */

static void
off_by_default(void)
{
	setup_phone("shennong", false);
	boot_args = "";
	hakios_synaptics_init();
	usleep(20000);
	CHECK(mappings == 0 && model.writes == 0 && asks == 0, "untouched by default");
}

static void
no_wiring(void)
{
	setup_phone("phone-i2c", false);
	boot_args = "touchscreen=1";
	hakios_synaptics_init();
	usleep(20000);
	CHECK(logged("touch: disabled: the board file does not say how the controller is wired (touch-spi { })"),
	    "said: %s", log_text);
	CHECK(model.writes == 0 && asks == 0, "untouched");
}

static void
look_only(void)
{
	setup_phone("shennong", true);
	boot_args = "touchscreen=-1";
	hakios_synaptics_init();
	WAIT_FOR(logged("nothing powered, configured or written"), 2000);
	CHECK(logged("syna: identify: TouchComm 1, mode 0x1 (application), part \"s3910p-test\""), "id: %s", log_text);
	CHECK(asks == 0 && io_on, "RPMh untouched on look");
	pins_as_found("look_only");
}

static void
look_in_reset(void)
{
	setup_phone("shennong", false);
	boot_args = "touchscreen=-1";
	hakios_synaptics_init();
	WAIT_FOR(logged("nothing powered, configured or written"), 2000);
	CHECK(logged("syna: reset is held low: chip not queried"), "said: %s", log_text);
	CHECK(asks == 0 && commands_seen == 0, "not queried");
	pins_as_found("look_in_reset");
}

static void
bootloader_to_app_and_touches(void)
{
	initial_mode = 0x0b;            /* boot loader */
	use_super_res = true;           /* 1/100 px super-resolution */
	setup_phone("shennong", false);
	boot_args = "touchscreen=1 syna_gap_us=0";
	hakios_synaptics_init();
	WAIT_FOR(logged("syna: touch screen ready"), 3000);
	CHECK(logged("syna: telling the chip to run its application"), "boot->app: %s", log_text);
	CHECK(logged("syna: touch screen ready, 1440 x 3200 (up to 10 fingers, 1/100 x 1/100 px)"), "ready: %s", log_text);
	CHECK((enabled_reports & (1u << 0x11)) != 0 && io_on, "enabled + powered");

	/* finger 0 lands near center (72000, 160000 in 1/100 px), moves, finger 1 lands at corner, both lift */
	const struct touch_obj f1[] = { { 0, 1, 72000, 160000 } };
	stage_touch_report(f1, 1);
	WAIT_FOR(posts >= 1, 1000);
	const struct touch_obj f2[] = { { 0, 1, 143999, 319999 }, { 1, 1, 0, 0 } };
	stage_touch_report(f2, 2);
	WAIT_FOR(posts >= 3, 1000);
	stage_touch_report(NULL, 0);
	WAIT_FOR(posts >= 5, 1000);

	CHECK(posts == 5, "posts=%u", posts);
	CHECK(posted[0].type == HAKIOS_TOUCH_DOWN && posted[0].finger == 0, "p0 down");
	CHECK(posted[1].type == HAKIOS_TOUCH_MOVE && posted[1].finger == 0 && posted[1].x == 65535 && posted[1].y == 65535,
	    "p1 max (%u,%u)", posted[1].x, posted[1].y);
	CHECK(posted[2].type == HAKIOS_TOUCH_DOWN && posted[2].finger == 1 && posted[2].x == 0 && posted[2].y == 0,
	    "p2 f1 down (%u,%u)", posted[2].x, posted[2].y);
	CHECK(posted[3].type == HAKIOS_TOUCH_UP && posted[4].type == HAKIOS_TOUCH_UP, "both lifted");

	quiesce();
	CHECK(!io_on && locks_in_quiesce == 0 && posts_in_quiesce == 0, "clean shutdown");
	CHECK(logged("syna: at the run's end:") && logged("supplies off"), "quiesce log: %s", log_text);
	pins_as_found("quiesce");
}

static void
touch_flip_and_swap(void)
{
	initial_mode = 0x01;
	use_super_res = false;
	cfg_max_x = 1000;
	cfg_max_y = 2000;
	setup_phone("shennong", false);
	boot_args = "touchscreen=1 touch_flip=3 syna_swap=1 syna_gap_us=0";
	hakios_synaptics_init();
	WAIT_FOR(logged("syna: touch screen ready"), 3000);
	CHECK(logged("1001 x 2001"), "dims: %s", log_text);

	/* finger 2 at (0, 2000) -> norm (0, 65535) -> swapped (65535, 0) -> flipped bit0|1 -> (0, 65535); plus non-finger cls=3 */
	const struct touch_obj f[] = { { 2, 1, 0, 2000 }, { 4, 3, 100, 100 } };
	stage_touch_report(f, 2);
	WAIT_FOR(posts >= 1, 1000);
	usleep(20000);
	CHECK(posts == 1 && posted[0].finger == 2 && posted[0].x == 0 && posted[0].y == 65535,
	    "flip+swap: posts=%u (%u,%u)", posts, posted[0].x, posted[0].y);
	quiesce();
	pins_as_found("flip_swap_quiesce");
}

static void
no_answer_gives_up(void)
{
	silent = true;
	setup_phone("shennong", false);
	boot_args = "touchscreen=1 syna_gap_us=0";
	hakios_synaptics_init();
	WAIT_FOR(logged("no Synaptics touch screen"), 4000);
	CHECK(logged("syna: resetting the chip once more"), "retried reset: %s", log_text);
	CHECK(!io_on, "powered off on failure");
	pins_as_found("no_answer_gives_up");
}

static bool
mid_clk_write(vm_offset_t address)
{
	static unsigned hits;
	return seen.touch_reports == 0 && logged("syna: touch screen ready") &&
	    address == model.base + 0x1000 * clk_pin + 4 && ++hits == 12;
}

static void
mid_transfer_quiesce(void)
{
	initial_mode = 0x01;
	use_super_res = false;
	setup_phone("shennong", false);
	boot_args = "touchscreen=1 syna_gap_us=0";
	stop_after = mid_clk_write;
	hakios_synaptics_init();
	WAIT_FOR(stopped, 3000);
	CHECK(stopped, "thread froze inside SPI clock toggle");
	stop_after = NULL;
	quiesce();
	CHECK(!io_on && locks_in_quiesce == 0 && posts_in_quiesce == 0, "powered off cleanly without lock");
	pins_as_found("mid_transfer_quiesce");
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "off_by_default", off_by_default },
		{ "no_wiring", no_wiring },
		{ "look_only", look_only },
		{ "look_in_reset", look_in_reset },
		{ "bootloader_to_app_and_touches", bootloader_to_app_and_touches },
		{ "touch_flip_and_swap", touch_flip_and_swap },
		{ "no_answer_gives_up", no_answer_gives_up },
		{ "mid_transfer_quiesce", mid_transfer_quiesce },
	};

	scenario_thread = pthread_self();
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			if (freopen("/dev/null", "w", stdout) == NULL) {
				return 2;
			}
			scenarios[i].run();
			fprintf(stderr, "%-30s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
