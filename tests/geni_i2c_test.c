/*
 * I2C through a serial engine (bsd/dev/board/soc/geni_i2c.h), polled, against a model of the engine with a
 * device on its bus (geni_model.h): the bus set up at a rate as Linux's i2c-qcom-geni.c sets it, and
 * transfers -- a register written and read back with the bus held between, more bytes than the FIFOs hold,
 * a last word not full -- and what goes wrong: no device at the address, one that stops taking data,
 * errors of the bus, a device that holds the bus, an engine that takes no cancel, a read ended short, a
 * FIFO status past its depth, an engine already busy, one not mapped. What setting it up wrote is put back.
 *
 *   geni_i2c_test SCENARIO
 */
#include "fakekernel.h"

#include "geni_model.h"

static uint32_t rd(vm_offset_t address) { return geni_model_rd(address); }
static void wr(vm_offset_t address, uint32_t value) { geni_model_wr(address, value); }

#include "board/geni_i2c.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static bool
said_is(const char *said, const char *expected)
{
	return said == expected || (said != NULL && expected != NULL && strcmp(said, expected) == 0);
}

static struct darwin_geni_i2c bus;

/* an engine with I2C firmware, the device at 0x38, the bus at 400 kHz from 19.2 MHz */
static void
up(void)
{
	geni_model_reset(GENI_SE_I2C);
	memset(&bus, 0, sizeof(bus));
	bus.se.name = "se2";
	bus.se.base = GENI_MODEL_BASE;
	bus.source_hz = 19200000;
	bus.clock_select = 0;
	CHECK(darwin_geni_i2c_setup(&bus, 400000) == NULL, "set up");
	geni.reads = geni.writes = 0;
}

/* the clock's divider and the SCL's counts of Linux's tables; FIFO mode; bytes most significant bit first */
static void
set_up(void)
{
	up();
	CHECK(*geni_reg(GENI_SE_CLK_SEL) == 0 && *geni_reg(GENI_SE_M_CLK_CFG) == (2u << 4 | 1) &&
	    *geni_reg(GENI_I2C_SCL_COUNTERS) == (5u << 20 | 11u << 10 | 22), "400 kHz from 19.2 MHz: %#x %#x", *geni_reg(GENI_SE_M_CLK_CFG),
	    *geni_reg(GENI_I2C_SCL_COUNTERS));
	CHECK(*geni_reg(GENI_SE_TX_PACKING_CFG0) == 0x7f8fe && *geni_reg(GENI_SE_RX_PACKING_CFG0) == 0x7f8fe, "most significant bit first");
	CHECK(*geni_reg(GENI_SE_RX_WATERMARK) == 15 && *geni_reg(GENI_SE_RX_RFR_WATERMARK) == 16 && (*geni_reg(GENI_SE_DMA_MODE_EN) & 1) == 0,
	    "geni_se_init(the TX FIFO's depth less one, its depth), FIFO mode");
	bus.source_hz = 32000000;
	bus.clock_select = 3;
	CHECK(darwin_geni_i2c_setup(&bus, 1000000) == NULL && *geni_reg(GENI_SE_CLK_SEL) == 3 &&
	    *geni_reg(GENI_SE_M_CLK_CFG) == (2u << 4 | 1) && *geni_reg(GENI_I2C_SCL_COUNTERS) == (3u << 20 | 5u << 10 | 15),
	    "1 MHz from 32 MHz, preset 3");
	CHECK(darwin_geni_i2c_setup(&bus, 100000) == NULL && *geni_reg(GENI_SE_M_CLK_CFG) == (12u << 4 | 1) &&
	    *geni_reg(GENI_I2C_SCL_COUNTERS) == (9u << 20 | 10u << 10 | 26), "100 kHz from 32 MHz");

	/* refused, nothing written: a rate without counts, a clock without them, other firmware */
	geni_model_reset(GENI_SE_I2C);
	bus = (struct darwin_geni_i2c){ .se = { .name = "se2", .base = GENI_MODEL_BASE }, .source_hz = 19200000 };
	CHECK(said_is(darwin_geni_i2c_setup(&bus, 3400000), GENI_I2C_SAYS_RATE), "3.4 MHz");
	bus.source_hz = 25000000;
	CHECK(said_is(darwin_geni_i2c_setup(&bus, 400000), GENI_I2C_SAYS_RATE), "from 25 MHz");
	bus.source_hz = 19200000;
	bus.clock_select = 8;
	CHECK(said_is(darwin_geni_i2c_setup(&bus, 400000), GENI_I2C_SAYS_RATE), "a preset there is not");
	bus.clock_select = 0;
	geni.protocol = GENI_SE_SPI;
	CHECK(said_is(darwin_geni_i2c_setup(&bus, 400000), GENI_SE_SAYS_PROTOCOL), "SPI firmware");
	CHECK(geni.writes == 0 && bus.timing == NULL, "nothing written: %u", geni.writes);
	CHECK(said_is(darwin_geni_i2c_transfer(&bus, &(struct darwin_geni_i2c_msg){ 0x38, true, (uint8_t[1]){ 0 }, 1 }, 1),
	    GENI_I2C_SAYS_NOT_SET_UP), "and no transfer after");
}

/* registers written, read back: the write with the bus held, the read with the stop; the address in [15:9] */
static void
write_read(void)
{
	uint8_t out[3] = { 0xa1, 0xb2, 0xc3 }, in[3] = { 0 };

	up();
	CHECK(darwin_geni_i2c_write_reg(&bus, 0x38, 0x10, out, 3) == NULL, "written");
	CHECK(geni.dev.reg[0x10] == 0xa1 && geni.dev.reg[0x11] == 0xb2 && geni.dev.reg[0x12] == 0xc3 && geni.dev.written == 3, "the device has them");
	CHECK(geni.commands == 1 && geni.stops == 1 && geni.op == GENI_I2C_WRITE && geni.addr == 0x38, "one write, stopped");
	CHECK(darwin_geni_i2c_read_reg(&bus, 0x38, 0x10, in, 3) == NULL && memcmp(in, out, 3) == 0, "read back: %02x %02x %02x", in[0], in[1],
	    in[2]);
	CHECK(geni.commands == 3 && geni.stops == 2 && geni.op == GENI_I2C_READ, "the register, then the read: one stop, after it");
	CHECK(geni.while_running == 0 && geni.over_depth == 0 && geni.elsewhere == 0, "nothing the engine would not take");
	CHECK(geni.status == 0, "its status cleared");
}

/* more than the FIFOs hold, both ways; reads of every length a last word can have, nothing past their end */
static void
long_and_odd(void)
{
	uint8_t out[101], in[100], small[8];
	struct darwin_geni_i2c_msg msg = { 0x38, false, out, sizeof(out) };

	up();
	out[0] = 0;
	for (unsigned i = 1; i < sizeof(out); i++) {
		out[i] = (uint8_t)(i * 7);
	}
	CHECK(darwin_geni_i2c_transfer(&bus, &msg, 1) == NULL, "100 bytes written");
	CHECK(geni.dev.written == 100 && geni.dev.reg[99] == (uint8_t)(100 * 7), "all of them");
	CHECK(geni.over_depth == 0 && geni.most_tx_words <= 16, "never more than the TX FIFO holds: %u", geni.most_tx_words);
	CHECK(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, sizeof(in)) == NULL && memcmp(in, out + 1, sizeof(in)) == 0, "100 bytes read");
	for (uint32_t length = 1; length <= 7; length++) {
		memset(small, 0xee, sizeof(small));
		CHECK(darwin_geni_i2c_read_reg(&bus, 0x38, 4, small, length) == NULL && memcmp(small, out + 5, length) == 0 && small[length] == 0xee,
		    "%u bytes, nothing past them", length);
	}
}

/* no device at the address: said, the command over (not cancelled), the next message not sent */
static void
addr_nack(void)
{
	uint8_t in[2];

	up();
	geni.dev.away = true;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2), GENI_I2C_SAYS_ADDR_NACK), "away");
	CHECK(geni.commands == 1 && geni.cancels == 0 && geni.status == 0, "the read never sent, nothing cancelled, the status cleared");
	geni.dev.away = false;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x39, 0, in, 2), GENI_I2C_SAYS_ADDR_NACK), "another address");
	CHECK(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2) == NULL, "and the bus works after");
}

/* a device that stops taking data: said apart from the address, the command cancelled */
static void
data_nack(void)
{
	uint8_t out[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

	up();
	geni.dev.nack_at = 3;
	CHECK(said_is(darwin_geni_i2c_write_reg(&bus, 0x38, 0x20, out, 8), GENI_I2C_SAYS_DATA_NACK), "the third byte");
	CHECK(geni.dev.written == 2 && geni.cancels == 1, "two taken, cancelled");
}

/* errors of the bus and of the engine: each said, the command cancelled */
static void
bus_errors(void)
{
	uint8_t in[2];

	up();
	geni.inject = GENI_I2C_BUS_PROTO;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2), GENI_I2C_SAYS_BUS_PROTO), "a stray start or stop");
	geni.inject = GENI_I2C_ARB_LOST;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2), GENI_I2C_SAYS_ARB_LOST), "arbitration lost");
	geni.inject = GENI_SE_M_ILLEGAL_CMD;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2), GENI_I2C_SAYS_FAILED), "an illegal command");
	CHECK(geni.cancels == 3 && geni.commands == 3, "each cancelled, the read not sent: %u %u", geni.cancels, geni.commands);
}

/* a device holding the bus: the time up, cancelled; an engine that takes no cancel, aborted; neither: said */
static void
held(void)
{
	uint8_t in[4];

	up();
	geni.dev.holds = true;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 4), GENI_I2C_SAYS_TIMEOUT), "held");
	CHECK(geni.cancels == 1 && geni.aborts == 0 && !geni.running, "cancelled");
	CHECK(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 4) == NULL, "let go: the bus works");
	geni.dev.holds = true;
	geni.no_cancel = true;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 4), GENI_I2C_SAYS_TIMEOUT) && geni.aborts == 1, "aborted");
	geni.dev.holds = true;
	geni.deaf = true;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 4), GENI_I2C_SAYS_TIMEOUT) && geni.aborts == 2, "neither");
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 4), GENI_I2C_SAYS_BUSY), "after which it is busy");
}

/* a read the engine ends short: said, not taken as whole; a TX FIFO status past its depth: nothing more put in */
static void
short_and_lying(void)
{
	uint8_t in[8], out[40] = { 0 };
	struct darwin_geni_i2c_msg msg = { 0x38, false, out, sizeof(out) };

	up();
	geni.short_by = 5;              /* (one word of the two: what a word holds is the read's length's to say) */
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 8), GENI_I2C_SAYS_SHORT), "3 of 8 bytes");
	CHECK(geni.cancels == 0 && geni.status == 0, "over, not cancelled, the status cleared");
	geni.short_by = 0;
	geni.tx_status_lies = true;
	geni.most_tx_words = 0;
	CHECK(said_is(darwin_geni_i2c_transfer(&bus, &msg, 1), GENI_I2C_SAYS_TIMEOUT), "a FIFO that reads all ones");
	CHECK(geni.over_depth == 0 && geni.most_tx_words == 0, "nothing put in it: %u", geni.most_tx_words);
}

/* refused before anything is written: a busy engine, a message of no bytes or none, a register write too long */
static void
refused(void)
{
	uint8_t byte = 0, many[32] = { 0 };
	struct darwin_geni_i2c_msg msgs[2] = { { 0x38, false, &byte, 1 }, { 0x38, true, &byte, 0 } };

	up();
	CHECK(said_is(darwin_geni_i2c_transfer(&bus, msgs, 2), GENI_I2C_SAYS_LENGTH), "a read of no bytes");
	msgs[1].length = 1;
	msgs[1].buf = NULL;
	CHECK(said_is(darwin_geni_i2c_transfer(&bus, msgs, 2), GENI_I2C_SAYS_LENGTH), "no buffer");
	CHECK(said_is(darwin_geni_i2c_write_reg(&bus, 0x38, 0, many, 0), GENI_I2C_SAYS_LENGTH) &&
	    said_is(darwin_geni_i2c_write_reg(&bus, 0x38, 0, many, 32), GENI_I2C_SAYS_LENGTH), "a register write of 0 or 32 bytes");
	geni.running = true;
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, &byte, 1), GENI_I2C_SAYS_BUSY), "busy");
	CHECK(geni.writes == 0 && geni.commands == 0, "nothing written: %u", geni.writes);
}

/* set up and used, then released: every register it wrote as it was, the SCL's counts too */
static void
released(void)
{
	uint32_t before[0x4000 / 4];
	uint8_t in[2];

	geni_model_reset(GENI_SE_I2C);
	for (uint32_t offset = 0; offset < 0x4000; offset += 4) {
		*geni_reg(offset) = 0x5000 + offset;
	}
	*geni_reg(GENI_SE_STATUS) = 0;
	memcpy(before, geni.regs, sizeof(before));
	bus = (struct darwin_geni_i2c){ .se = { .name = "se2", .base = GENI_MODEL_BASE }, .source_hz = 19200000 };
	CHECK(darwin_geni_i2c_setup(&bus, 400000) == NULL && darwin_geni_i2c_setup(&bus, 100000) == NULL, "set up twice");
	CHECK(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2) == NULL, "used");
	darwin_geni_i2c_release(&bus);
	for (unsigned i = 0; i < GENI_SE_KEPT; i++) {
		CHECK(*geni_reg(darwin_geni_se_kept[i]) == before[darwin_geni_se_kept[i] / 4], "%#x put back", darwin_geni_se_kept[i]);
	}
	CHECK(*geni_reg(GENI_I2C_SCL_COUNTERS) == before[GENI_I2C_SCL_COUNTERS / 4], "the SCL's counts put back: %#x",
	    *geni_reg(GENI_I2C_SCL_COUNTERS));
	CHECK(bus.timing == NULL && said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2), GENI_I2C_SAYS_NOT_SET_UP), "and not used after");
}

/* an engine not mapped: refused, nothing read or written */
static void
unmapped(void)
{
	uint8_t in[2];

	geni_model_reset(GENI_SE_I2C);
	bus = (struct darwin_geni_i2c){ .se = { .name = "se2" }, .source_hz = 19200000 };
	CHECK(said_is(darwin_geni_i2c_setup(&bus, 400000), GENI_SE_SAYS_NOT_MAPPED), "refused");
	CHECK(said_is(darwin_geni_i2c_read_reg(&bus, 0x38, 0, in, 2), GENI_I2C_SAYS_NOT_SET_UP), "no transfer");
	darwin_geni_i2c_release(&bus);
	CHECK(geni.reads == 0 && geni.writes == 0, "nothing read (%u) or written (%u)", geni.reads, geni.writes);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "set_up", set_up }, { "write_read", write_read }, { "long_and_odd", long_and_odd }, { "addr_nack", addr_nack },
		{ "data_nack", data_nack }, { "bus_errors", bus_errors }, { "held", held }, { "short_and_lying", short_and_lying }, { "refused", refused },
		{ "released", released }, { "unmapped", unmapped },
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
			fprintf(stderr, "%-20s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
