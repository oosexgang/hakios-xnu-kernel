/*
 * A UART through a serial engine (bsd/dev/board/soc/geni_uart.h), polled, against a model of the engine with
 * UART firmware (geni_model.h): set up as Linux's qcom_geni_serial.c sets one up; bytes sent, more than
 * the TX FIFO holds; bytes read, a last word part full, one that says more bytes than a word holds, the
 * read's errors; the read stopped and started again, aborted when it takes no cancel; and what goes
 * wrong sending -- an error, a FIFO that stays full, a command that never ends. Everything put back.
 *
 *   geni_uart_test SCENARIO
 */
#include "fakekernel.h"

#include "geni_model.h"

static uint32_t rd(vm_offset_t address) { return geni_model_rd(address); }
static void wr(vm_offset_t address, uint32_t value) { geni_model_wr(address, value); }

#include "board/geni_uart.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static bool
said_is(const char *said, const char *expected)
{
	return said == expected || (said != NULL && expected != NULL && strcmp(said, expected) == 0);
}

static struct darwin_geni_uart uart;

/* an engine with UART firmware, 115200 baud from 7.3728 MHz (16 samples a bit: a divider of 4), flow by CTS/RFR */
static void
up(void)
{
	geni_model_reset(GENI_SE_UART);
	memset(&uart, 0, sizeof(uart));
	uart.se.name = "se7";
	uart.se.base = GENI_MODEL_BASE;
	CHECK(darwin_geni_uart_setup(&uart, 0, 4, true) == NULL, "set up");
	geni.reads = geni.writes = 0;
}

/* the registers qcom_geni_serial.c writes, the read started; refused, nothing written, for other firmware or a clock there is not */
static void
set_up(void)
{
	up();
	CHECK(*geni_reg(GENI_UART_TX_TRANS_CFG) == 0 && *geni_reg(GENI_UART_TX_WORD_LEN) == 8 && *geni_reg(GENI_UART_RX_WORD_LEN) == 8 &&
	    *geni_reg(GENI_UART_RX_STALE_CNT) == 160, "8N1, CTS minded, a read ended after sixteen characters' silence");
	CHECK(*geni_reg(GENI_SE_TX_PACKING_CFG0) == 0x4380e && *geni_reg(GENI_SE_RX_PACKING_CFG1) == 0xc3e0e, "bytes least significant first");
	CHECK(*geni_reg(GENI_SE_M_CLK_CFG) == (4u << 4 | 1) && *geni_reg(GENI_SE_S_CLK_CFG) == (4u << 4 | 1), "both sequencers' clocks");
	CHECK(*geni_reg(GENI_SE_RX_WATERMARK) == 2 && *geni_reg(GENI_SE_RX_RFR_WATERMARK) == 14 &&
	    (*geni_reg(GENI_SE_M_IRQ_EN) & GENI_SE_M_TX_WATERMARK) == 0, "UART_RX_WM, RFR two words before full, no TX watermark");
	CHECK(geni.s_running && geni.s_starts == 1, "the read started");
	CHECK(darwin_geni_uart_setup(&uart, 0, 4, false) == NULL && *geni_reg(GENI_UART_TX_TRANS_CFG) == 2, "no flow control: CTS ignored");
	CHECK(geni.s_starts == 2 && geni.s_overruns == 0 && geni.s_cancels == 1, "set up again: the read stopped before it is started again");
	CHECK(darwin_geni_uart_sampling(0x20050000) == 16 && darwin_geni_uart_sampling(0x20040000) == 32 &&
	    darwin_geni_uart_sampling(0x30000000) == 16, "sixteen samples a bit from QUP 2.5 on, 32 before");

	geni_model_reset(GENI_SE_UART);
	memset(&uart, 0, sizeof(uart));
	uart.se.name = "se7";
	uart.se.base = GENI_MODEL_BASE;
	CHECK(said_is(darwin_geni_uart_setup(&uart, 8, 4, true), GENI_UART_SAYS_CLOCK) &&
	    said_is(darwin_geni_uart_setup(&uart, 0, 0, true), GENI_UART_SAYS_CLOCK), "a preset or divider there is not");
	geni.protocol = GENI_SE_I2C;
	CHECK(said_is(darwin_geni_uart_setup(&uart, 0, 4, true), GENI_SE_SAYS_PROTOCOL), "I2C firmware");
	CHECK(geni.writes == 0 && !uart.set_up, "nothing written: %u", geni.writes);
	CHECK(said_is(darwin_geni_uart_write(&uart, (const uint8_t *)"x", 1, 1000), GENI_UART_SAYS_NOT_SET_UP), "not sent");
}

/* bytes out as one command; more than the TX FIFO holds, never more in it */
static void
sent(void)
{
	uint8_t packet[150];

	up();
	CHECK(darwin_geni_uart_write(&uart, (const uint8_t *)"\x01\x03\x0c\x00", 4, 10000) == NULL, "an HCI reset");
	CHECK(geni.uart_sent == 4 && memcmp(geni.uart_out, "\x01\x03\x0c\x00", 4) == 0 && geni.commands == 1, "out, one command");
	for (unsigned i = 0; i < sizeof(packet); i++) {
		packet[i] = (uint8_t)(i ^ 0x5a);
	}
	CHECK(darwin_geni_uart_write(&uart, packet, sizeof(packet), 10000) == NULL, "150 bytes");
	CHECK(geni.uart_sent == 154 && memcmp(geni.uart_out + 4, packet, sizeof(packet)) == 0 && *geni_reg(GENI_UART_TX_TRANS_LEN) == 150,
	    "all of them, the command's length theirs");
	CHECK(geni.over_depth == 0 && geni.most_tx_words <= 16 && geni.while_running == 0, "never past the FIFO, no command over another");
	CHECK(darwin_geni_uart_write(&uart, packet, 0, 10000) == NULL && geni.commands == 2, "nothing: no command");
	geni.status |= GENI_SE_M_CMD_DONE;      /* (a done left from before, on a line slower than the writes) */
	geni.slow = 4;
	CHECK(darwin_geni_uart_write(&uart, packet, sizeof(packet), 10000) == NULL &&
	    darwin_geni_uart_write(&uart, packet, 4, 10000) == NULL && geni.while_running == 0, "an old done not taken for this one's");
	CHECK(geni.status == 0 && geni.s_running, "the status cleared, the read still running");
}

/* sending gone wrong: each said and the command cancelled, and the next send works */
static void
send_fails(void)
{
	uint8_t packet[100] = { 0 };

	up();
	geni.inject = GENI_SE_M_ILLEGAL_CMD;
	CHECK(said_is(darwin_geni_uart_write(&uart, packet, 8, 10000), GENI_UART_SAYS_TX_ERROR), "an error");
	geni.dev.holds = true;                  /* (the line held: nothing goes out) */
	CHECK(said_is(darwin_geni_uart_write(&uart, packet, 8, 10000), GENI_UART_SAYS_TIMEOUT), "never done");
	geni.dev.holds = true;                  /* (a cancel lets the model's line go) */
	CHECK(said_is(darwin_geni_uart_write(&uart, packet, 100, 10000), GENI_UART_SAYS_TX_FULL), "a FIFO that stays full");
	CHECK(geni.over_depth == 0, "and nothing past it");
	geni.dev.holds = false;
	CHECK(geni.cancels == 3 && !geni.running, "each cancelled: %u", geni.cancels);
	CHECK(darwin_geni_uart_write(&uart, packet, 8, 10000) == NULL, "then sent");
}

/* bytes in, the last word part full; a last word that says five bytes thrown away; the read's errors cleared */
static void
read_bytes(void)
{
	uint8_t byte, got[16];
	unsigned n = 0;

	up();
	CHECK(!darwin_geni_uart_byte(&uart, &byte), "nothing yet");
	geni_uart_feed((const uint8_t *)"\x04\x0e\x04\x01\x03\x0c", 6);
	while (n < sizeof(got) && darwin_geni_uart_byte(&uart, &got[n])) {
		n++;
	}
	CHECK(n == 6 && memcmp(got, "\x04\x0e\x04\x01\x03\x0c", 6) == 0, "an event of six bytes, no more: %u", n);
	geni_uart_feed((const uint8_t *)"\x00\x01\x02\x03", 4);
	geni.s_status |= 1u << 1;               /* (an overrun said) */
	n = 0;
	while (n < sizeof(got) && darwin_geni_uart_byte(&uart, &got[n])) {
		n++;
	}
	CHECK(n == 4 && got[3] == 3 && uart.rx_errors == 1 && (geni.s_status & GENI_UART_S_ERRORS) == 0, "a whole word; the error cleared");
	geni_uart_feed((const uint8_t *)"\xaa", 1);
	geni.bad_last = 5;
	CHECK(!darwin_geni_uart_byte(&uart, &byte) && uart.thrown == 1 && geni.rx_head == geni.rx_tail, "a word of five bytes: thrown away");
	geni.bad_last = 0;
	geni_uart_feed((const uint8_t *)"\xbb", 1);
	CHECK(darwin_geni_uart_byte(&uart, &byte) && byte == 0xbb, "and the next read");
}

/* the read stopped and started again, the FIFO emptied; aborted when it takes no cancel; neither: false, not started over it */
static void
restarted(void)
{
	uint8_t byte;

	up();
	geni_uart_feed((const uint8_t *)"stale", 5);
	CHECK(darwin_geni_uart_byte(&uart, &byte) && byte == 's', "a byte of a word taken, three left of it");
	CHECK(darwin_geni_uart_restart_rx(&uart) && geni.s_cancels == 1 && geni.s_starts == 2 && geni.s_running, "cancelled, started again");
	CHECK(geni.rx_head == geni.rx_tail && !darwin_geni_uart_byte(&uart, &byte), "nothing of before left, of the word taken neither");
	geni.s_running = false;                 /* (the read ended by itself) */
	CHECK(darwin_geni_uart_restart_rx(&uart) && geni.s_cancels == 1 && geni.s_starts == 3, "not running: no cancel, started");
	geni.s_no_cancel = true;
	CHECK(darwin_geni_uart_restart_rx(&uart) && geni.s_aborts == 1 && geni.s_starts == 4, "aborted");
	geni.s_deaf = true;
	CHECK(!darwin_geni_uart_restart_rx(&uart) && geni.s_starts == 4 && geni.s_overruns == 0, "neither: not started over it");
}

/* released: the read stopped, every register as it was found */
static void
released(void)
{
	uint32_t before[0x4000 / 4];

	geni_model_reset(GENI_SE_UART);
	for (uint32_t offset = 0; offset < 0x2000; offset += 4) {
		*geni_reg(offset) = 0x7000 + offset;
	}
	*geni_reg(GENI_SE_STATUS) = 0;
	memcpy(before, geni.regs, sizeof(before));
	memset(&uart, 0, sizeof(uart));
	uart.se.name = "se7";
	uart.se.base = GENI_MODEL_BASE;
	CHECK(darwin_geni_uart_setup(&uart, 1, 4, true) == NULL && darwin_geni_uart_setup(&uart, 1, 2, false) == NULL, "set up twice");
	CHECK(darwin_geni_uart_write(&uart, (const uint8_t *)"ab", 2, 10000) == NULL, "used");
	darwin_geni_uart_release(&uart);
	CHECK(!geni.s_running && !uart.set_up, "the read stopped");
	for (unsigned i = 0; i < GENI_SE_KEPT; i++) {
		CHECK(*geni_reg(darwin_geni_se_kept[i]) == before[darwin_geni_se_kept[i] / 4], "%#x put back", darwin_geni_se_kept[i]);
	}
	for (unsigned i = 0; i < GENI_UART_KEPT; i++) {
		CHECK(*geni_reg(darwin_geni_uart_kept[i]) == before[darwin_geni_uart_kept[i] / 4], "%#x put back", darwin_geni_uart_kept[i]);
	}
	CHECK(said_is(darwin_geni_uart_write(&uart, (const uint8_t *)"ab", 2, 10000), GENI_UART_SAYS_NOT_SET_UP) &&
	    !darwin_geni_uart_restart_rx(&uart), "not used after");
}

/* an engine not mapped: refused, nothing read or written */
static void
unmapped(void)
{
	uint8_t byte;

	geni_model_reset(GENI_SE_UART);
	memset(&uart, 0, sizeof(uart));
	uart.se.name = "se7";
	CHECK(said_is(darwin_geni_uart_setup(&uart, 0, 4, true), GENI_SE_SAYS_NOT_MAPPED), "refused");
	CHECK(!darwin_geni_uart_byte(&uart, &byte) && !darwin_geni_uart_restart_rx(&uart), "nothing read");
	darwin_geni_uart_release(&uart);
	CHECK(geni.reads == 0 && geni.writes == 0, "nothing read (%u) or written (%u)", geni.reads, geni.writes);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "set_up", set_up }, { "sent", sent }, { "send_fails", send_fails }, { "read_bytes", read_bytes }, { "restarted", restarted },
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
