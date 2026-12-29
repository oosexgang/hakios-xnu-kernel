/*
 * A serial engine of Qualcomm's QUP (GENI): what every engine has, whichever protocol its firmware speaks
 * -- SPI, UART, I2C -- the way Linux's drivers/soc/qcom/qcom-geni-se.c has it. What the touch controllers'
 * SPI, Bluetooth's UART and an I2C bus each wrote out again: the firmware's protocol and whether the FIFO
 * interface is there; the FIFOs' depth and width; the engine set up for FIFO mode (geni_se_init()); how
 * bytes are packed into FIFO words (geni_se_config_packing()); the clock divider for a rate; a command
 * cancelled, or aborted when it does not take the cancel.
 *
 * What it writes in setting the engine up is read first and kept (darwin_geni_se_save()), and
 * darwin_geni_se_restore() puts it back: a driver leaves the engine as it found it.
 *
 * Where the engine is comes from the board; its clock (the GCC's branch and RCG, bsd/dev/board/soc/qcom_cc.h) is the
 * driver's to switch on before any of this: a read of an engine without its clock can hang the bus. The
 * file that includes this one has rd() and wr() (board/mmio.h). Register layout: Linux
 * include/linux/soc/qcom/geni-se.h.
 */
#ifndef DARWIN_GENI_SE_H
#define DARWIN_GENI_SE_H

#include <stdbool.h>
#include <stdint.h>

#include "log.h"
#include "time.h"

#define GENI_SE_FORCE_DEFAULT   0x020
#define GENI_SE_OUTPUT_CTRL     0x024
#define GENI_SE_CGC_CTRL        0x028
#define GENI_SE_STATUS          0x040           /* [0] the main sequencer runs a command, [12] the secondary */
#define GENI_SE_M_CLK_CFG       0x048           /* [15:4] the divider, [0] the clock on */
#define GENI_SE_S_CLK_CFG       0x04c
#define GENI_SE_IF_DISABLE_RO   0x064           /* [0] no FIFO interface: the engine is the GPI DMA's */
#define GENI_SE_FW_REVISION_RO  0x068           /* [15:8] the protocol, [7:0] the firmware's version */
#define GENI_SE_CLK_SEL         0x07c           /* [2:0] which of the clock's preset rates */
#define GENI_SE_BYTE_GRAN       0x254
#define GENI_SE_DMA_MODE_EN     0x258
#define GENI_SE_TX_PACKING_CFG0 0x260
#define GENI_SE_TX_PACKING_CFG1 0x264
#define GENI_SE_RX_PACKING_CFG0 0x284
#define GENI_SE_RX_PACKING_CFG1 0x288
#define GENI_SE_M_CMD0          0x600           /* [31:27] the operation, [26:0] its parameters */
#define GENI_SE_M_CMD_CTRL      0x604           /* [2] cancel, [1] abort */
#define GENI_SE_M_IRQ_STATUS    0x610
#define GENI_SE_M_IRQ_EN        0x614
#define GENI_SE_M_IRQ_CLEAR     0x618
#define GENI_SE_S_IRQ_EN        0x644
#define GENI_SE_S_IRQ_CLEAR     0x648
#define GENI_SE_TX_FIFO         0x700
#define GENI_SE_RX_FIFO         0x780
#define GENI_SE_TX_FIFO_STATUS  0x800           /* [27:0] words in it */
#define GENI_SE_RX_FIFO_STATUS  0x804           /* [31] the last, [30:28] its valid bytes, [24:0] words */
#define GENI_SE_TX_WATERMARK    0x80c
#define GENI_SE_RX_WATERMARK    0x810
#define GENI_SE_RX_RFR_WATERMARK 0x814
#define GENI_SE_DMA_TX_IRQ_CLR  0xc44
#define GENI_SE_DMA_RX_IRQ_CLR  0xd44
#define GENI_SE_GSI_EVENT_EN    0xe18
#define GENI_SE_IRQ_EN          0xe1c           /* [3] secondary, [2] main sequencer's status, [1:0] DMA */
#define GENI_SE_HW_PARAM_0      0xe24           /* the TX FIFO: [29:24] width in bits, [21:16] depth in words */
#define GENI_SE_HW_PARAM_1      0xe28           /* the RX FIFO, the same */
#define GENI_SE_DMA_GENERAL_CFG 0xe30
#define GENI_SE_SIZE            0x4000UL

/* the main sequencer's status (M_IRQ_STATUS), as geni-se.h names its bits */
#define GENI_SE_M_CMD_DONE      (1u << 0)
#define GENI_SE_M_CMD_OVERRUN   (1u << 1)
#define GENI_SE_M_ILLEGAL_CMD   (1u << 2)
#define GENI_SE_M_CMD_FAILURE   (1u << 3)
#define GENI_SE_M_CMD_CANCEL    (1u << 4)
#define GENI_SE_M_CMD_ABORT     (1u << 5)
#define GENI_SE_M_GP_IRQ(n)     (1u << (9 + (n)))       /* the protocol's own: I2C's NACK is 1 */
#define GENI_SE_M_RX_FIFO_RD_ERR (1u << 24)
#define GENI_SE_M_RX_FIFO_WR_ERR (1u << 25)
#define GENI_SE_M_RX_WATERMARK  (1u << 26)
#define GENI_SE_M_RX_LAST       (1u << 27)
#define GENI_SE_M_TX_FIFO_RD_ERR (1u << 28)
#define GENI_SE_M_TX_FIFO_WR_ERR (1u << 29)
#define GENI_SE_M_TX_WATERMARK  (1u << 30)
#define GENI_SE_M_ERRORS        (GENI_SE_M_CMD_OVERRUN | GENI_SE_M_ILLEGAL_CMD | GENI_SE_M_CMD_FAILURE | GENI_SE_M_RX_FIFO_RD_ERR | \
	                         GENI_SE_M_RX_FIFO_WR_ERR | GENI_SE_M_TX_FIFO_RD_ERR | GENI_SE_M_TX_FIFO_WR_ERR)
/* what a polled driver wants to see in the status: the command's end, its errors, the FIFOs' marks */
#define GENI_SE_M_POLLED        0x7fc07fffu

/* the protocols, as the firmware says it (enum geni_se_protocol_type) */
#define GENI_SE_NONE            0
#define GENI_SE_SPI             1
#define GENI_SE_UART            2
#define GENI_SE_I2C             3
#define GENI_SE_I3C             4

#define GENI_SE_CANCEL_US       20000           /* geni-se's drivers wait a second for a cancel; polled, less */

#define GENI_SE_SAYS_PROTOCOL   "the serial engine's firmware speaks another protocol"
#define GENI_SE_SAYS_NO_FIFO    "the serial engine's FIFO interface is disabled (it is the GPI DMA's)"
#define GENI_SE_SAYS_FIFO       "the serial engine reports no usable FIFO"
#define GENI_SE_SAYS_NOT_MAPPED "the serial engine is not mapped"

/* the registers setting an engine up writes, kept to be put back */
static const uint16_t darwin_geni_se_kept[] = {
	GENI_SE_FORCE_DEFAULT, GENI_SE_OUTPUT_CTRL, GENI_SE_CGC_CTRL, GENI_SE_M_CLK_CFG, GENI_SE_S_CLK_CFG, GENI_SE_CLK_SEL,
	GENI_SE_BYTE_GRAN, GENI_SE_DMA_MODE_EN, GENI_SE_TX_PACKING_CFG0, GENI_SE_TX_PACKING_CFG1, GENI_SE_RX_PACKING_CFG0,
	GENI_SE_RX_PACKING_CFG1, GENI_SE_M_IRQ_EN, GENI_SE_S_IRQ_EN, GENI_SE_TX_WATERMARK, GENI_SE_RX_WATERMARK,
	GENI_SE_RX_RFR_WATERMARK, GENI_SE_GSI_EVENT_EN, GENI_SE_IRQ_EN, GENI_SE_DMA_GENERAL_CFG,
};
#define GENI_SE_KEPT            (sizeof(darwin_geni_se_kept) / sizeof(darwin_geni_se_kept[0]))

/* one engine, as a driver keeps it */
struct darwin_geni_se {
	const char *    name;           /* in what is said: "se7", "touch's engine" */
	vm_offset_t     base;           /* mapped (GENI_SE_SIZE); 0: nothing is touched */
	uint32_t        qup_version;    /* the wrapper's QUP_HW_VER (major [31:28], minor [27:16]); 0: not known, taken as older than 3.10 */
	uint32_t        tx_depth, rx_depth, tx_width;   /* (darwin_geni_se_check() reads them) */
	bool            saved;
	uint32_t        kept[GENI_SE_KEPT];
};

static inline uint32_t
darwin_geni_se_rd(const struct darwin_geni_se *se, uint32_t reg)
{
	return rd(se->base + reg);
}

static inline void
darwin_geni_se_wr(const struct darwin_geni_se *se, uint32_t reg, uint32_t value)
{
	wr(se->base + reg, value);
}

/* the protocol the engine's firmware speaks (geni_se_read_proto()) */
static inline uint32_t __attribute__((unused))
darwin_geni_se_protocol(const struct darwin_geni_se *se)
{
	return darwin_geni_se_rd(se, GENI_SE_FW_REVISION_RO) >> 8 & 0xff;
}

/* a FIFO's depth in words, from HW_PARAM_0 (TX) or _1 (RX): [21:16], or [23:16] from QUP 3.10 on */
static inline uint32_t
darwin_geni_se_fifo_depth(const struct darwin_geni_se *se, bool rx)
{
	uint32_t mask = se->qup_version >> 28 > 3 || (se->qup_version >> 28 == 3 && (se->qup_version >> 16 & 0xfff) >= 10) ? 0xff : 0x3f;

	return darwin_geni_se_rd(se, rx ? GENI_SE_HW_PARAM_1 : GENI_SE_HW_PARAM_0) >> 16 & mask;
}

/* the TX FIFO's width in bits ([29:24]) */
static inline uint32_t
darwin_geni_se_fifo_width(const struct darwin_geni_se *se)
{
	return darwin_geni_se_rd(se, GENI_SE_HW_PARAM_0) >> 24 & 0x3f;
}

/*
 * Before anything is written: the engine's firmware speaks `protocol', it has its FIFO interface, and
 * FIFOs of 32-bit words at least four deep (their depth and width kept in `se'). NULL, or what is wrong;
 * nothing is written either way.
 */
static inline const char * __attribute__((unused))
darwin_geni_se_check(struct darwin_geni_se *se, uint32_t protocol)
{
	uint32_t revision;

	if (se->base == 0) {
		return GENI_SE_SAYS_NOT_MAPPED;
	}
	revision = darwin_geni_se_rd(se, GENI_SE_FW_REVISION_RO);
	if ((revision >> 8 & 0xff) != protocol) {
		darwin_say("geni: %s: its firmware (revision %#x) speaks protocol %u, not %u\n", se->name, revision, revision >> 8 & 0xff,
		    protocol);
		return GENI_SE_SAYS_PROTOCOL;
	}
	if (darwin_geni_se_rd(se, GENI_SE_IF_DISABLE_RO) & 1) {
		darwin_say("geni: %s: no FIFO interface\n", se->name);
		return GENI_SE_SAYS_NO_FIFO;
	}
	se->tx_depth = darwin_geni_se_fifo_depth(se, false);
	se->rx_depth = darwin_geni_se_fifo_depth(se, true);
	se->tx_width = darwin_geni_se_fifo_width(se);
	if (se->tx_depth < 4 || se->rx_depth < 4 || se->tx_width != 32) {
		darwin_say("geni: %s: FIFOs of %u and %u words of %u bits\n", se->name, se->tx_depth, se->rx_depth, se->tx_width);
		return GENI_SE_SAYS_FIFO;
	}
	return NULL;
}

/* What setting the engine up writes, read and kept (once: a second call keeps what was kept) */
static inline void __attribute__((unused))
darwin_geni_se_save(struct darwin_geni_se *se)
{
	if (se->base == 0 || se->saved) {
		return;
	}
	for (unsigned i = 0; i < GENI_SE_KEPT; i++) {
		se->kept[i] = darwin_geni_se_rd(se, darwin_geni_se_kept[i]);
	}
	se->saved = true;
}

/* ... and put back, the clock's last; its status cleared. Nothing sleeps or says anything here. */
static inline void __attribute__((unused))
darwin_geni_se_restore(struct darwin_geni_se *se)
{
	if (se->base == 0 || !se->saved) {
		return;
	}
	for (unsigned i = 0; i < GENI_SE_KEPT; i++) {
		darwin_geni_se_wr(se, darwin_geni_se_kept[i], se->kept[i]);
	}
	darwin_geni_se_wr(se, GENI_SE_M_IRQ_CLEAR, 0xffffffff);
	darwin_geni_se_wr(se, GENI_SE_S_IRQ_CLEAR, 0xffffffff);
	se->saved = false;
}

/*
 * The engine in FIFO mode, as geni_se_init() and geni_se_select_mode(GENI_SE_FIFO) set it up: every
 * interrupt cleared, its clocks' gating and its outputs at their defaults, DMA off, the RX watermarks,
 * and the main and secondary sequencers' status bits enabled as `m_irq', `s_irq' say (the status a
 * polled driver reads follows these enables; the interrupt itself stays masked at the GIC). What it
 * writes is kept first (darwin_geni_se_save()).
 */
static inline void __attribute__((unused))
darwin_geni_se_init(struct darwin_geni_se *se, uint32_t rx_wm, uint32_t rx_rfr, uint32_t m_irq, uint32_t s_irq)
{
	if (se->base == 0) {
		return;
	}
	darwin_geni_se_save(se);
	/* geni_se_irq_clear() */
	darwin_geni_se_wr(se, GENI_SE_GSI_EVENT_EN, 0);
	darwin_geni_se_wr(se, GENI_SE_M_IRQ_CLEAR, 0xffffffff);
	darwin_geni_se_wr(se, GENI_SE_S_IRQ_CLEAR, 0xffffffff);
	darwin_geni_se_wr(se, GENI_SE_DMA_TX_IRQ_CLR, 0xffffffff);
	darwin_geni_se_wr(se, GENI_SE_DMA_RX_IRQ_CLR, 0xffffffff);
	/* geni_se_io_init() */
	darwin_geni_se_wr(se, GENI_SE_CGC_CTRL, darwin_geni_se_rd(se, GENI_SE_CGC_CTRL) | 0x7f);
	darwin_geni_se_wr(se, GENI_SE_DMA_GENERAL_CFG, darwin_geni_se_rd(se, GENI_SE_DMA_GENERAL_CFG) | 0xf);
	darwin_geni_se_wr(se, GENI_SE_OUTPUT_CTRL, 0x7f);
	darwin_geni_se_wr(se, GENI_SE_FORCE_DEFAULT, 1);
	/* the FIFO mode: the sequencers' status on, DMA off */
	darwin_geni_se_wr(se, GENI_SE_IRQ_EN, darwin_geni_se_rd(se, GENI_SE_IRQ_EN) | 0xc);
	darwin_geni_se_wr(se, GENI_SE_DMA_MODE_EN, darwin_geni_se_rd(se, GENI_SE_DMA_MODE_EN) & ~1u);
	darwin_geni_se_wr(se, GENI_SE_RX_WATERMARK, rx_wm);
	darwin_geni_se_wr(se, GENI_SE_RX_RFR_WATERMARK, rx_rfr);
	darwin_geni_se_wr(se, GENI_SE_TX_WATERMARK, 0);
	darwin_geni_se_wr(se, GENI_SE_M_IRQ_EN, darwin_geni_se_rd(se, GENI_SE_M_IRQ_EN) | m_irq);
	darwin_geni_se_wr(se, GENI_SE_S_IRQ_EN, darwin_geni_se_rd(se, GENI_SE_S_IRQ_EN) | s_irq);
}

/*
 * The packing of `bpw'-bit words, `pack_words' of them to a FIFO word, most significant bit first or
 * not, for TX and RX: geni_se_config_packing(). False (nothing written) for what four packing vectors
 * cannot say.
 */
static inline bool __attribute__((unused))
darwin_geni_se_packing(struct darwin_geni_se *se, unsigned bpw, unsigned pack_words, bool msb_first, bool tx, bool rx)
{
	uint32_t cfg[4] = { 0 }, cfg0, cfg1;
	int idx_start = msb_first ? (int)bpw - 1 : 0, idx = idx_start, idx_delta = msb_first ? -8 : 8, temp_bpw = (int)bpw;
	unsigned iter = ((bpw + 7) / 8 * 8) * pack_words / 8;

	if (se->base == 0 || bpw == 0 || bpw > 32 || iter == 0 || iter > 4) {
		return false;
	}
	darwin_geni_se_save(se);
	for (unsigned i = 0; i < iter; i++) {
		uint32_t len = (uint32_t)(temp_bpw < 8 ? temp_bpw : 8) - 1;

		cfg[i] = (uint32_t)idx << 5 | (uint32_t)msb_first << 4 | len << 1;
		if (temp_bpw <= 8) {
			idx = (int)((i + 1) * 8) + idx_start;
			temp_bpw = (int)bpw;
		} else {
			idx += idx_delta;
			temp_bpw -= 8;
		}
	}
	cfg[iter - 1] |= 1;             /* the stop bit */
	cfg0 = cfg[0] | cfg[1] << 10;
	cfg1 = cfg[2] | cfg[3] << 10;
	if (tx) {
		darwin_geni_se_wr(se, GENI_SE_TX_PACKING_CFG0, cfg0);
		darwin_geni_se_wr(se, GENI_SE_TX_PACKING_CFG1, cfg1);
	}
	if (rx) {
		darwin_geni_se_wr(se, GENI_SE_RX_PACKING_CFG0, cfg0);
		darwin_geni_se_wr(se, GENI_SE_RX_PACKING_CFG1, cfg1);
	}
	if (pack_words != 0 || bpw == 32) {
		darwin_geni_se_wr(se, GENI_SE_BYTE_GRAN, bpw / 16);
	}
	return true;
}

/*
 * Which of the engine's clock's preset rates (`rates', `count' of them, in Hz: the RCG's table, the
 * chip's) and which divider make `want_hz' (geni_se_clk_freq_match()): a rate that `want_hz' divides
 * exactly, the first; else, unless `exact', the one whose divided rate comes nearest from below. The
 * divider is the rate over `want_hz', rounded up: the engine never runs faster than asked. False when
 * none does.
 */
static inline bool __attribute__((unused))
darwin_geni_se_clock_plan(const uint32_t *rates, unsigned count, uint32_t want_hz, bool exact, unsigned *index, uint32_t *divider)
{
	uint32_t best = UINT32_MAX;
	bool found = false;

	if (want_hz == 0) {
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		uint32_t div, delta;

		if (rates[i] < want_hz) {
			continue;
		}
		div = (rates[i] + want_hz - 1) / want_hz;
		if (rates[i] % want_hz == 0 && div <= 0xfff) {
			*index = i;
			*divider = div;
			return true;
		}
		delta = want_hz - rates[i] / div;
		if (!exact && delta < best && div <= 0xfff) {
			best = delta;
			*index = i;
			*divider = div;
			found = true;
		}
	}
	return found;
}

/* The engine's clock: preset `select', divided by `divider', for the main and (`secondary') the secondary sequencer */
static inline bool __attribute__((unused))
darwin_geni_se_clock(struct darwin_geni_se *se, unsigned select, uint32_t divider, bool secondary)
{
	if (se->base == 0 || select > 7 || divider == 0 || divider > 0xfff) {
		return false;
	}
	darwin_geni_se_save(se);
	darwin_geni_se_wr(se, GENI_SE_CLK_SEL, select);
	darwin_geni_se_wr(se, GENI_SE_M_CLK_CFG, divider << 4 | 1);
	if (secondary) {
		darwin_geni_se_wr(se, GENI_SE_S_CLK_CFG, divider << 4 | 1);
	}
	return true;
}

/* wait for a status bit of the main sequencer, `us' at most */
static inline bool
darwin_geni_se_wait(const struct darwin_geni_se *se, uint32_t bit, uint32_t us)
{
	for (uint32_t waited = 0;; waited += 10) {
		if (darwin_geni_se_rd(se, GENI_SE_M_IRQ_STATUS) & bit) {
			return true;
		}
		if (waited >= us) {
			return false;
		}
		spin_us(10);
	}
}

/*
 * The main sequencer's command taken back: cancelled, or aborted when it does not take the cancel
 * (geni_se_cancel_m_cmd(), geni_se_abort_m_cmd()); what is left in the RX FIFO read away, the status
 * cleared. False, and said, when it took neither.
 */
static inline bool __attribute__((unused))
darwin_geni_se_cancel(const struct darwin_geni_se *se)
{
	bool done;

	if (se->base == 0) {
		return false;
	}
	darwin_geni_se_wr(se, GENI_SE_M_CMD_CTRL, 1u << 2);
	done = darwin_geni_se_wait(se, GENI_SE_M_CMD_CANCEL, GENI_SE_CANCEL_US);
	if (!done) {
		darwin_geni_se_wr(se, GENI_SE_M_CMD_CTRL, 1u << 1);
		done = darwin_geni_se_wait(se, GENI_SE_M_CMD_ABORT, GENI_SE_CANCEL_US);
	}
	for (unsigned i = 0; i < 256 && (darwin_geni_se_rd(se, GENI_SE_RX_FIFO_STATUS) & 0x01ffffff); i++) {
		(void)darwin_geni_se_rd(se, GENI_SE_RX_FIFO);
	}
	darwin_geni_se_wr(se, GENI_SE_M_IRQ_CLEAR, 0xffffffff);
	if (!done) {
		darwin_say("geni: %s takes neither a cancel nor an abort (status %#x)\n", se->name,
		    darwin_geni_se_rd(se, GENI_SE_STATUS));
	}
	return done;
}

#endif /* DARWIN_GENI_SE_H */
