/*
 * What every serial engine of Qualcomm's QUP has (bsd/dev/board/soc/geni_se.h), against a model of one
 * (geni_model.h): its firmware's protocol and its FIFOs checked before anything is written; the engine set
 * up for FIFO mode, its packing and its clock as Linux's qcom-geni-se.c writes them, and put back as it
 * was found; the divider for a rate from the clock's preset rates; a command cancelled, or aborted.
 *
 *   geni_se_test SCENARIO
 */
#include "fakekernel.h"

#include "geni_model.h"

static uint32_t rd(vm_offset_t address) { return geni_model_rd(address); }
static void wr(vm_offset_t address, uint32_t value) { geni_model_wr(address, value); }

#include "board/geni_se.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static bool
said_is(const char *said, const char *expected)
{
	return said != NULL && strcmp(said, expected) == 0;
}

static struct darwin_geni_se se = { .name = "se4", .base = GENI_MODEL_BASE };

/* a protocol other than the one asked, no FIFO interface, FIFOs too small: refused, nothing written; the depth's field wider from QUP 3.10 */
static void
checked(void)
{
	geni_model_reset(GENI_SE_I2C);
	CHECK(darwin_geni_se_check(&se, GENI_SE_I2C) == NULL && se.tx_depth == 16 && se.rx_depth == 16 && se.tx_width == 32,
	    "an I2C engine: FIFOs of %u and %u words of %u bits", se.tx_depth, se.rx_depth, se.tx_width);
	CHECK(darwin_geni_se_protocol(&se) == GENI_SE_I2C, "its protocol");
	CHECK(said_is(darwin_geni_se_check(&se, GENI_SE_SPI), GENI_SE_SAYS_PROTOCOL), "not SPI");
	geni.no_fifo = true;
	CHECK(said_is(darwin_geni_se_check(&se, GENI_SE_I2C), GENI_SE_SAYS_NO_FIFO), "no FIFO interface");
	geni.no_fifo = false;
	geni.rx_depth = 2;
	CHECK(said_is(darwin_geni_se_check(&se, GENI_SE_I2C), GENI_SE_SAYS_FIFO), "an RX FIFO of two words");
	geni.rx_depth = 16;
	geni.width = 8;
	CHECK(said_is(darwin_geni_se_check(&se, GENI_SE_I2C), GENI_SE_SAYS_FIFO), "words of 8 bits");
	CHECK(geni.writes == 0, "nothing written: %u", geni.writes);

	geni.width = 32;
	geni.tx_depth = geni.rx_depth = 0x90;   /* (bit 23: only QUP 3.10 and later have it in the field) */
	CHECK(darwin_geni_se_check(&se, GENI_SE_I2C) == NULL && se.tx_depth == 0x10, "before 3.10, [21:16] only: %#x", se.tx_depth);
	se.qup_version = 0x300a0000;
	CHECK(darwin_geni_se_check(&se, GENI_SE_I2C) == NULL && se.tx_depth == 0x90, "3.10: [23:16]: %#x", se.tx_depth);
	se.qup_version = 0x40000000;
	CHECK(darwin_geni_se_check(&se, GENI_SE_I2C) == NULL && se.tx_depth == 0x90, "4.0: [23:16]: %#x", se.tx_depth);
	se.qup_version = 0;
}

/* set up as geni_se_init() sets it, packing and clock; every register put back as it was found */
static void
init_and_restore(void)
{
	uint32_t before[0x4000 / 4];
	struct darwin_geni_se mine = { .name = "se4", .base = GENI_MODEL_BASE };

	geni_model_reset(GENI_SE_I2C);
	for (unsigned i = 0; i < GENI_SE_KEPT; i++) {
		*geni_reg(darwin_geni_se_kept[i]) = 0x100 + i;         /* (what a boot loader left) */
	}
	*geni_reg(GENI_SE_DMA_MODE_EN) = 1;
	memcpy(before, geni.regs, sizeof(before));
	darwin_geni_se_init(&mine, 13, 14, GENI_SE_M_POLLED, 0);
	CHECK((*geni_reg(GENI_SE_CGC_CTRL) & 0x7f) == 0x7f && (*geni_reg(GENI_SE_DMA_GENERAL_CFG) & 0xf) == 0xf &&
	    *geni_reg(GENI_SE_OUTPUT_CTRL) == 0x7f && *geni_reg(GENI_SE_FORCE_DEFAULT) == 1, "the defaults");
	CHECK((*geni_reg(GENI_SE_DMA_MODE_EN) & 1) == 0 && *geni_reg(GENI_SE_GSI_EVENT_EN) == 0 && (*geni_reg(GENI_SE_IRQ_EN) & 0xc) == 0xc,
	    "FIFO mode: DMA off, the sequencers' status on");
	CHECK(*geni_reg(GENI_SE_RX_WATERMARK) == 13 && *geni_reg(GENI_SE_RX_RFR_WATERMARK) == 14 &&
	    (*geni_reg(GENI_SE_M_IRQ_EN) & GENI_SE_M_POLLED) == GENI_SE_M_POLLED, "the watermarks and the status asked for");
	CHECK(darwin_geni_se_packing(&mine, 8, 4, true, true, true) && darwin_geni_se_clock(&mine, 0, 7, false), "packing and clock");
	CHECK(*geni_reg(GENI_SE_M_CLK_CFG) == (7u << 4 | 1) && *geni_reg(GENI_SE_CLK_SEL) == 0 && *geni_reg(GENI_SE_S_CLK_CFG) == 0x100 + 4,
	    "the main sequencer's clock, the secondary's left: %#x", *geni_reg(GENI_SE_S_CLK_CFG));
	darwin_geni_se_restore(&mine);
	for (unsigned i = 0; i < GENI_SE_KEPT; i++) {
		CHECK(*geni_reg(darwin_geni_se_kept[i]) == before[darwin_geni_se_kept[i] / 4], "register %#x put back: %#x, was %#x",
		    darwin_geni_se_kept[i], *geni_reg(darwin_geni_se_kept[i]), before[darwin_geni_se_kept[i] / 4]);
	}
	CHECK(!mine.saved, "and forgotten");
	darwin_geni_se_init(&mine, 1, 2, 0, 0);
	darwin_geni_se_init(&mine, 3, 4, 0, 0);
	darwin_geni_se_restore(&mine);
	CHECK(*geni_reg(GENI_SE_RX_WATERMARK) == before[GENI_SE_RX_WATERMARK / 4], "set up twice: what was there first put back");
	CHECK(geni.elsewhere == 0, "nothing outside the engine");
}

/* the packing vectors geni_se_config_packing() makes: bytes least or most significant bit first, 32-bit words */
static void
packing(void)
{
	geni_model_reset(GENI_SE_UART);
	CHECK(darwin_geni_se_packing(&se, 8, 4, false, true, true), "8 bits, four a word");
	CHECK(*geni_reg(GENI_SE_TX_PACKING_CFG0) == 0x4380e && *geni_reg(GENI_SE_TX_PACKING_CFG1) == 0xc3e0e &&
	    *geni_reg(GENI_SE_RX_PACKING_CFG0) == 0x4380e && *geni_reg(GENI_SE_RX_PACKING_CFG1) == 0xc3e0e && *geni_reg(GENI_SE_BYTE_GRAN) == 0,
	    "a UART's: %#x %#x", *geni_reg(GENI_SE_TX_PACKING_CFG0), *geni_reg(GENI_SE_TX_PACKING_CFG1));
	CHECK(darwin_geni_se_packing(&se, 8, 4, true, true, false), "most significant first, TX only");
	CHECK(*geni_reg(GENI_SE_TX_PACKING_CFG0) == 0x7f8fe && *geni_reg(GENI_SE_TX_PACKING_CFG1) == 0xffefe &&
	    *geni_reg(GENI_SE_RX_PACKING_CFG0) == 0x4380e, "SPI's and I2C's, RX left: %#x %#x", *geni_reg(GENI_SE_TX_PACKING_CFG0),
	    *geni_reg(GENI_SE_TX_PACKING_CFG1));
	CHECK(darwin_geni_se_packing(&se, 32, 1, false, true, true) && *geni_reg(GENI_SE_BYTE_GRAN) == 2, "a 32-bit word: granularity 2");
	CHECK(darwin_geni_se_packing(&se, 16, 2, false, true, true) && *geni_reg(GENI_SE_BYTE_GRAN) == 1 &&
	    (*geni_reg(GENI_SE_TX_PACKING_CFG1) >> 10 & 1) == 1, "16 bits, two a word: the stop in the fourth vector");
	geni.writes = 0;
	CHECK(!darwin_geni_se_packing(&se, 32, 2, false, true, true) && !darwin_geni_se_packing(&se, 0, 4, false, true, true) &&
	    !darwin_geni_se_packing(&se, 8, 0, false, true, true), "what four vectors cannot say: refused");
	CHECK(geni.writes == 0, "and nothing written");
}

/* the clock's preset rate a rate divides, the first; else the nearest from below; a divider never makes it faster */
static void
clock_plan(void)
{
	static const uint32_t rates[] = { 7372800, 14745600, 19200000, 29491200, 32000000, 48000000, 64000000, 80000000, 96000000, 100000000 };
	unsigned index = 99;
	uint32_t divider = 0;

	CHECK(darwin_geni_se_clock_plan(rates, 10, 1000000, true, &index, &divider) && index == 4 && divider == 32, "1 MHz: 32 MHz / 32: %u %u",
	    index, divider);
	CHECK(darwin_geni_se_clock_plan(rates, 10, 115200 * 16, true, &index, &divider) && index == 0 && divider == 4,
	    "a UART's 115200 * 16: the first rate / 4");
	CHECK(!darwin_geni_se_clock_plan(rates + 2, 1, 3000000, true, &index, &divider), "3 MHz of 19.2 exactly: none");
	CHECK(darwin_geni_se_clock_plan(rates + 2, 1, 3000000, false, &index, &divider) && divider == 7 && 19200000 / divider <= 3000000,
	    "nearest from below: 19.2 / %u", divider);
	CHECK(darwin_geni_se_clock_plan(rates, 3, 2500000, false, &index, &divider) && index == 0 && divider == 3,
	    "the nearest of several: %u / %u", index, divider);
	CHECK(!darwin_geni_se_clock_plan(rates, 10, 200000000, false, &index, &divider), "faster than every rate: none");
	CHECK(!darwin_geni_se_clock_plan(rates, 10, 0, false, &index, &divider), "0 Hz: none");
	CHECK(!darwin_geni_se_clock_plan(rates, 1, 1000, false, &index, &divider), "a divider past 12 bits: none");
	geni_model_reset(GENI_SE_SPI);
	CHECK(!darwin_geni_se_clock(&se, 8, 1, false) && !darwin_geni_se_clock(&se, 0, 0, false) && !darwin_geni_se_clock(&se, 0, 0x1000, false),
	    "a preset or divider there is not: refused");
	CHECK(geni.writes == 0, "nothing written");
}

/* a command that does not end: cancelled; one that takes no cancel, aborted; one that takes neither, said; the RX FIFO emptied */
static void
cancel(void)
{
	geni_model_reset(GENI_SE_I2C);
	geni.running = true;
	geni.dev.holds = true;
	geni.rx_tail = 3;
	CHECK(darwin_geni_se_cancel(&se) && geni.cancels == 1 && geni.aborts == 0, "cancelled");
	CHECK(geni.rx_head == geni.rx_tail && geni.status == 0, "the RX FIFO read away, the status cleared");
	geni_model_reset(GENI_SE_I2C);
	geni.running = true;
	geni.no_cancel = true;
	CHECK(darwin_geni_se_cancel(&se) && geni.cancels == 1 && geni.aborts == 1, "aborted");
	geni_model_reset(GENI_SE_I2C);
	geni.running = true;
	geni.deaf = true;
	CHECK(!darwin_geni_se_cancel(&se) && geni.aborts == 1, "neither: said");
}

/* an engine that is not mapped: nothing read or written */
static void
unmapped(void)
{
	struct darwin_geni_se none = { .name = "se9" };

	geni_model_reset(GENI_SE_I2C);
	CHECK(said_is(darwin_geni_se_check(&none, GENI_SE_I2C), GENI_SE_SAYS_NOT_MAPPED), "refused");
	darwin_geni_se_init(&none, 1, 2, 0, 0);
	darwin_geni_se_save(&none);
	darwin_geni_se_restore(&none);
	CHECK(!darwin_geni_se_packing(&none, 8, 4, false, true, true) && !darwin_geni_se_clock(&none, 0, 1, false) &&
	    !darwin_geni_se_cancel(&none), "refused");
	CHECK(geni.reads == 0 && geni.writes == 0, "nothing read (%u) or written (%u)", geni.reads, geni.writes);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "checked", checked }, { "init_and_restore", init_and_restore }, { "packing", packing }, { "clock_plan", clock_plan },
		{ "cancel", cancel }, { "unmapped", unmapped },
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
